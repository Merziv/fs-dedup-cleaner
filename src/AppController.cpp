#include "AppController.h"
#include "AppControllerInternal.h"

#include "AppVariantListModel.h"
#include "CompletionSound.h"
#include "DatabaseRelocationHelperClient.h"
#include "DatabaseSchema.h"
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "DuplicateQueryService.h"
#include "DurableScanState.h"
#include "FileIdentityQt.h"
#include "PathUtils.h"
#include "ResourceGovernor.h"
#include "ShutdownCoordinator.h"
#include "SourceVolumeHealth.h"
#include "WorkScheduler.h"

#include <QtConcurrent/QtConcurrent>
#include <QtCore/QByteArray>
#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QLocale>
#include <QtCore/QMetaObject>
#include <QtCore/QPointer>
#include <QtCore/QScopeGuard>
#include <QtCore/QSettings>
#include <QtCore/QStorageInfo>
#include <QtCore/QUuid>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtGui/QStyleHints>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

using app_controller_internal::kBackgroundMaintenanceIdleDelayMs;
using app_controller_internal::checkedCountWithBaseline;
using app_controller_internal::isPauseAcknowledgementStage;
using app_controller_internal::scanTerminationReasonName;
using app_controller_internal::storagePathsEqual;
using app_controller_internal::logScanDiagnosticEvent;
using app_controller_internal::directoryIssueWriterRunner;
using app_controller_internal::logDirectoryIssueRecovery;
using app_controller_internal::formatBytes;
using app_controller_internal::appendApplicationDirectoryProtection;
using app_controller_internal::discoveryConfigurationForAuthorization;
using app_controller_internal::classifyApplicationScanConfiguration;

namespace {

// For this long after saved discovery progress, the main strip prefers the active
// discovery/validation state over a writer wait. A heartbeat then clears the marker.
constexpr qint64 kRecentScanDiscoveryMovementWindowMs = 2'000;

void applyQtColorSchemeForThemeMode(const QString& normalizedMode)
{
  QStyleHints* const styleHints = QGuiApplication::styleHints();
  if (styleHints == nullptr)
  {
    return;
  }
  if (normalizedMode == QStringLiteral("light"))
  {
    styleHints->setColorScheme(Qt::ColorScheme::Light);
  }
  else if (normalizedMode == QStringLiteral("dark"))
  {
    styleHints->setColorScheme(Qt::ColorScheme::Dark);
  }
  else
  {
    styleHints->setColorScheme(Qt::ColorScheme::Unknown);
  }
}

struct ScanPlanSnapshot final
{
  qint64 discoveredCandidates = 0;
  qint64 plannedTotal = 0;
  qint64 elapsedMs = 0;
  qint64 estimatedRemainingMs = -1;
  bool plannedTotalFinal = false;
  bool etaStable = false;
  bool candidatePlanCountSessionWide = false;
  int candidatePlanGeneration = 0;
  qint64 processedBaseline = 0;
  bool processedBaselineKnown = false;
  bool plannedTotalProvisional = false;
};

ScanPlanSnapshot scanPlanSnapshot(const ScanProgress& progress) noexcept
{
  const qint64 processed = qMax<qint64>(0, progress.processed);
  const qint64 total = qMax<qint64>(0, progress.total);
  const qint64 discovered = qMax<qint64>(
    0,
    qMax<qint64>(progress.discoveredCandidates, qMax(processed, total)));
  const qint64 planned = progress.plannedTotalFinal
                           ? qMax<qint64>(0, progress.plannedTotal)
                           : qMax<qint64>(0, qMax(progress.plannedTotal, discovered));
  return ScanPlanSnapshot{
    discovered,
    planned,
    qMax<qint64>(0, progress.elapsedMs),
    progress.etaStable && progress.estimatedRemainingMs >= 0
      ? progress.estimatedRemainingMs
      : qint64{-1},
    progress.plannedTotalFinal,
    progress.etaStable && progress.estimatedRemainingMs >= 0,
    progress.candidatePlanCountSessionWide,
    qMax(0, progress.candidatePlanGeneration),
    progress.candidatePlanInvalidated ? 0 : qMax<qint64>(0, progress.processedBaseline),
    !progress.candidatePlanInvalidated && progress.processedBaselineKnown,
    !progress.plannedTotalFinal && progress.plannedTotalProvisional,
  };
}

void mergeScanPlanSnapshot(ScanProgress& destination, const ScanPlanSnapshot& prior) noexcept
{
  const auto enforceProcessedFloor = [&destination]() noexcept {
    // The final membership fence can lower the discovered count, but the total can't drop below
    // what is already processed. This matters when a packet from a newer plan generation replaces
    // an older final snapshot and carries a larger processed count.
    if (destination.candidatePlanInvalidated)
    {
      destination.processedBaseline = 0;
      destination.processedBaselineKnown = false;
    }
    const qint64 processed = checkedCountWithBaseline(
      destination.processed,
      destination.processedBaselineKnown ? destination.processedBaseline : 0);
    destination.discoveredCandidates = qMax(destination.discoveredCandidates, processed);
    destination.plannedTotal = qMax(destination.plannedTotal, processed);
    destination.remainingKnown = qMax<qint64>(
      0, destination.plannedTotal - processed);
  };
  const ScanPlanSnapshot current = scanPlanSnapshot(destination);
  if (destination.candidatePlanInvalidated)
  {
    // Invalidation drops the old membership even when the session reuses its generation number. A
    // packet from before it can still be merged with the marker, so don't carry over its final
    // total, discovered count or ETA.
    destination.discoveredCandidates = current.discoveredCandidates;
    destination.plannedTotal = qMax<qint64>(
      current.plannedTotal, current.discoveredCandidates);
    destination.plannedTotalFinal = false;
    destination.plannedTotalProvisional = false;
    destination.candidatePlanCountSessionWide = current.candidatePlanCountSessionWide;
    destination.candidatePlanGeneration = current.candidatePlanGeneration;
    destination.processedBaseline = 0;
    destination.processedBaselineKnown = false;
    destination.remainingKnown = qMax<qint64>(
      0,
      destination.plannedTotal
        - checkedCountWithBaseline(destination.processed, 0));
    destination.elapsedMs = qMax(current.elapsedMs, prior.elapsedMs);
    destination.estimatedRemainingMs = -1;
    destination.etaStable = false;
    enforceProcessedFloor();
    return;
  }
  const bool generationsComparable = current.candidatePlanCountSessionWide
                                     && prior.candidatePlanCountSessionWide
                                     && current.candidatePlanGeneration > 0
                                     && prior.candidatePlanGeneration > 0;
  if (generationsComparable && current.candidatePlanGeneration != prior.candidatePlanGeneration)
  {
    const ScanPlanSnapshot& selected =
      current.candidatePlanGeneration > prior.candidatePlanGeneration ? current : prior;
    destination.discoveredCandidates = selected.discoveredCandidates;
    destination.plannedTotal = selected.plannedTotal;
    destination.plannedTotalFinal = selected.plannedTotalFinal;
    destination.plannedTotalProvisional = selected.plannedTotalProvisional;
    destination.candidatePlanCountSessionWide = selected.candidatePlanCountSessionWide;
    destination.candidatePlanGeneration = selected.candidatePlanGeneration;
    destination.processedBaseline = selected.processedBaseline;
    destination.processedBaselineKnown = selected.processedBaselineKnown;
    destination.elapsedMs = qMax(current.elapsedMs, prior.elapsedMs);
    destination.remainingKnown = qMax<qint64>(
      0, destination.plannedTotal - qMax<qint64>(0, destination.processed));
    enforceProcessedFloor();
    destination.estimatedRemainingMs = selected.etaStable
                                         ? selected.estimatedRemainingMs
                                         : qint64{-1};
    destination.etaStable = selected.etaStable
                            && selected.estimatedRemainingMs >= 0;
    return;
  }
  destination.discoveredCandidates = qMax(current.discoveredCandidates, prior.discoveredCandidates);
  if (current.plannedTotalFinal)
  {
    destination.plannedTotal = current.plannedTotal;
  }
  else if (prior.plannedTotalFinal)
  {
    destination.plannedTotal = prior.plannedTotal;
  }
  else
  {
    destination.plannedTotal = qMax<qint64>(
      qMax(current.plannedTotal, prior.plannedTotal), destination.discoveredCandidates);
  }
  destination.elapsedMs = qMax(current.elapsedMs, prior.elapsedMs);
  destination.plannedTotalFinal = current.plannedTotalFinal || prior.plannedTotalFinal;
  destination.plannedTotalProvisional =
    !destination.plannedTotalFinal && current.plannedTotalProvisional;
  destination.candidatePlanCountSessionWide = current.candidatePlanCountSessionWide
                                              || prior.candidatePlanCountSessionWide;
  destination.candidatePlanGeneration = qMax(
    current.candidatePlanGeneration, prior.candidatePlanGeneration);
  // The baseline is fixed per generation for this run. Don't add later Head commits again when a
  // Prepared packet replaces it.
  destination.processedBaseline = prior.processedBaselineKnown
                                    ? prior.processedBaseline : current.processedBaseline;
  destination.processedBaselineKnown = prior.processedBaselineKnown || current.processedBaselineKnown;
  destination.remainingKnown = qMax<qint64>(
    0, destination.plannedTotal - qMax<qint64>(0, destination.processed));
  enforceProcessedFloor();

  // The ETA has to come from the packet that supplied the total. A Prepared packet can be newer
  // than the final Head packet of the same generation, and its empty ETA must not erase the final
  // one. So the current packet wins if it is final, then a final prior packet, then the current
  // one.
  const ScanPlanSnapshot& etaSource =
    current.plannedTotalFinal ? current
                              : prior.plannedTotalFinal ? prior : current;
  destination.estimatedRemainingMs = etaSource.etaStable
                                       ? etaSource.estimatedRemainingMs
                                       : qint64{-1};
  destination.etaStable = etaSource.etaStable
                          && etaSource.estimatedRemainingMs >= 0;
}

bool createFutureSchemaGuard(
  const QString& databasePath,
  const dedup::DatabaseStoragePhysicalIdentity& expectedDatabaseIdentity,
  QString* errorMessage)
{
  const QString temporaryPath =
    databasePath
    + QStringLiteral(".future-schema-guard-%1.tmp")
        .arg(QUuid::createUuid().toString(QUuid::Id128));
  const QString connectionName =
    QStringLiteral("storage_guard_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
#ifdef Q_OS_WIN
  // Hold the old database's folder while the guard is created and published. The final rename goes
  // through the temporary file's handle below, and this lease covers path lookups while SQLite
  // creates the file and it is flushed.
  auto guardParentLease = dedup::inspectPhysicalDirectoryForNamespaceLease(
    dedup::nativePath(QFileInfo(databasePath).absolutePath()));
  if (!guardParentLease)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "Could not retain the database parent namespace for the compatibility guard.");
    }
    return false;
  }
#endif
  bool success = false;
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setDatabaseName(temporaryPath);
    if (!database.open())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage =
          QStringLiteral("Could not create the compatibility guard: %1")
            .arg(database.lastError().text());
      }
    }
    else if (!dedup::enableAndVerifyForeignKeys(database, errorMessage))
    {
      database.close();
    }
    else
    {
      QSqlQuery query(database);
      success =
        query.exec(QStringLiteral("PRAGMA journal_mode = DELETE")) && query.next()
        && query.exec(
          QStringLiteral("PRAGMA user_version = %1").arg(dedup::kCurrentDatabaseSchemaVersion))
        && query.exec(QStringLiteral("PRAGMA quick_check")) && query.next()
        && query.value(0).toString().compare(QStringLiteral("ok"), Qt::CaseInsensitive) == 0;
      if (!success && errorMessage != nullptr)
      {
        *errorMessage =
          QStringLiteral("Could not create the compatibility guard: %1")
            .arg(query.lastError().text());
      }
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connectionName);
  if (!success)
  {
    static_cast<void>(dedup::DatabaseRelocationService::removeDatabaseAndSidecars(temporaryPath));
    return false;
  }

#ifdef Q_OS_WIN
  auto inspectedTemporary = dedup::inspectPhysicalFile(
    dedup::nativePath(temporaryPath), {}, dedup::FileContentLeaseMode::NoDeleteSharing);
  if (!inspectedTemporary)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "Could not retain the compatibility guard identity before durable flush.");
    }
    static_cast<void>(dedup::DatabaseRelocationService::removeDatabaseAndSidecars(temporaryPath));
    return false;
  }
  const HANDLE temporaryHandle =
    reinterpret_cast<HANDLE>(inspectedTemporary->handle.get());
  const bool flushed = temporaryHandle != nullptr && FlushFileBuffers(temporaryHandle) != FALSE;
  const DWORD flushError = flushed ? ERROR_SUCCESS : GetLastError();
  if (!flushed)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage =
        QStringLiteral("Could not durably flush the compatibility guard (Windows error %1).")
          .arg(flushError);
    }
    static_cast<void>(dedup::DatabaseRelocationService::removeDatabaseAndSidecars(temporaryPath));
    return false;
  }
  auto flushedIdentity = dedup::revalidatePhysicalFileHandle(*inspectedTemporary);
  if (!flushedIdentity || !dedup::sameContentSnapshot(inspectedTemporary->identity, *flushedIdentity))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "The compatibility guard changed during durable flush.");
    }
    static_cast<void>(dedup::DatabaseRelocationService::removeDatabaseAndSidecars(temporaryPath));
    return false;
  }
  const dedup::PhysicalFileIdentity temporaryIdentity = inspectedTemporary->identity;
  inspectedTemporary->handle.reset();
  inspectedTemporary->ancestorHandles.clear();
  inspectedTemporary->ancestorIdentities.clear();
  // The parent lease denies the share mode that the mutation-handle API needs on ancestors. Release
  // it right before taking the temporary file's publication lease. That API and the rename both
  // check the expected identity again.
  guardParentLease->handle.reset();
  guardParentLease->ancestorHandles.clear();
  guardParentLease->ancestorIdentities.clear();
  auto temporaryMutation = dedup::openPhysicalFileForMutation(
    dedup::nativePath(temporaryPath), temporaryIdentity);
  if (!temporaryMutation)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "Could not acquire the compatibility guard publication handle.");
    }
    return false;
  }
  if (!dedup::DatabaseRelocationService::removeDatabaseAndSidecars(
        databasePath, expectedDatabaseIdentity, errorMessage))
  {
    return false;
  }
  auto renamedGuard = dedup::renamePhysicalFileByHandle(
    std::move(*temporaryMutation),
    dedup::nativePath(databasePath),
    dedup::HandleRenamePolicy::SameVolumeRecovery);
  if (!renamedGuard)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "The old database was safely retired, but the compatibility guard could not be "
        "published. The guard remains at '%1' for manual recovery.")
                        .arg(temporaryPath);
    }
    return false;
  }
  // The mutation lease blocks writers. Release it only after the rename and the destination check,
  // so SQLite can open the published guard for the read-only validation below.
  renamedGuard->handle.reset();
  renamedGuard->ancestorHandles.clear();
  renamedGuard->ancestorIdentities.clear();
#else
  if (!QFile::rename(temporaryPath, databasePath))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage =
        QStringLiteral("Could not atomically publish the compatibility guard.");
    }
    static_cast<void>(dedup::DatabaseRelocationService::removeDatabaseAndSidecars(temporaryPath));
    return false;
  }
#endif

  for (const QString& suffix :
       {QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")})
  {
    const QString sidecarPath = databasePath + suffix;
    if (
      QFileInfo::exists(sidecarPath)
      && !dedup::DatabaseRelocationService::removeDatabaseAndSidecars(sidecarPath))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage =
          QStringLiteral("The compatibility guard is active, but sidecar '%1' remains.")
            .arg(sidecarPath);
      }
      return false;
    }
  }

  const QString validationConnectionName =
    QStringLiteral("storage_guard_validation_%1")
      .arg(QUuid::createUuid().toString(QUuid::Id128));
  bool guardValid = false;
  {
    QSqlDatabase validation =
      QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), validationConnectionName);
    validation.setDatabaseName(databasePath);
    validation.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    if (validation.open() && dedup::enableAndVerifyForeignKeys(validation, errorMessage))
    {
      QSqlQuery query(validation);
      guardValid =
        query.exec(QStringLiteral("PRAGMA user_version")) && query.next()
        && query.value(0).toInt() == dedup::kCurrentDatabaseSchemaVersion;
      validation.close();
    }
  }
  QSqlDatabase::removeDatabase(validationConnectionName);
  if (!guardValid && errorMessage != nullptr)
  {
    *errorMessage =
      QStringLiteral("The published compatibility guard could not be validated.");
  }
  return guardValid;
}

// Time budgets for directory-issue recovery. Startup keeps it short. A scan start may take longer
// because the user is already waiting. Unfinished passes continue on the next dispatch.
constexpr qint64 kStartupDirectoryIssueRecoveryBudgetMs = 1'000;

// GUI stall probe: tick well under the warning gap, so a reported gap overstates the real
// block by at most one interval.
constexpr int kGuiStallProbeIntervalMs = 250;

constexpr qint64 kGuiStallWarningGapMs = 1'000;

constexpr qint64 kGuiStallDebuggerPauseCpuThresholdMs = 100;

constexpr qint64 kGuiHandlerSlowMs = 100;

// Milliseconds the machine has been awake. QElapsedTimer keeps counting through sleep and
// hibernation on Windows, so a resume would read as one huge GUI stall.
qint64 awakeUptimeMs()
{
#ifdef Q_OS_WIN
  ULONGLONG awake100ns = 0;
  static_cast<void>(::QueryUnbiasedInterruptTime(&awake100ns));
  return static_cast<qint64>(awake100ns / 10'000);
#else
  return std::chrono::duration_cast<std::chrono::milliseconds>(
           std::chrono::steady_clock::now().time_since_epoch())
    .count();
#endif
}

// Cumulative user+kernel CPU time of the calling thread in milliseconds, or -1 if unavailable.
qint64 currentThreadCpuMs()
{
#ifdef Q_OS_WIN
  FILETIME creationTime{};
  FILETIME exitTime{};
  FILETIME kernelTime{};
  FILETIME userTime{};
  if (::GetThreadTimes(::GetCurrentThread(), &creationTime, &exitTime, &kernelTime, &userTime)
      == FALSE)
  {
    return -1;
  }
  ULARGE_INTEGER kernel{};
  kernel.LowPart = kernelTime.dwLowDateTime;
  kernel.HighPart = kernelTime.dwHighDateTime;
  ULARGE_INTEGER user{};
  user.LowPart = userTime.dwLowDateTime;
  user.HighPart = userTime.dwHighDateTime;
  return static_cast<qint64>((kernel.QuadPart + user.QuadPart) / 10'000ULL);
#else
  struct timespec ts{};
  if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
  {
    return -1;
  }
  return static_cast<qint64>(ts.tv_sec) * 1'000 + static_cast<qint64>(ts.tv_nsec) / 1'000'000;
#endif
}

bool isDebuggerAttached()
{
#ifdef Q_OS_WIN
  return ::IsDebuggerPresent() != FALSE;
#else
  return false;
#endif
}

void logDatabaseInitializationTiming(
  const QString& operationId,
  const QString& stage,
  const QString& state,
  const qint64 elapsedMs,
  const bool cancellationRequested,
  const QString& detail = {}) noexcept
{
  try
  {
    QJsonObject fields;
    fields.insert(QStringLiteral("event"), QStringLiteral("database_initialization_stage"));
    fields.insert(QStringLiteral("stage"), stage);
    fields.insert(QStringLiteral("state"), state);
    fields.insert(QStringLiteral("elapsed_ms"), qMax<qint64>(0, elapsedMs));
    fields.insert(QStringLiteral("cancel_requested"), cancellationRequested);
    if (!detail.trimmed().isEmpty())
    {
      fields.insert(
        QStringLiteral("detail"), dedup::diagnostics::sanitizeMessage(detail).left(512));
    }
    const dedup::diagnostics::OperationScope operation(operationId);
    qCInfo(dedup::diagnostics::startup).noquote()
      << QString::fromUtf8(QJsonDocument(fields).toJson(QJsonDocument::Compact));
  }
  catch (...)
  {
    // Timing is only informational, so errors here must not affect startup.
  }
}

class DatabaseInitializationStageTimer final
{
public:
  DatabaseInitializationStageTimer(
    QString operationId, QString stage, std::function<bool()> cancellationProbe)
    : m_operationId(std::move(operationId))
    , m_stage(std::move(stage))
    , m_cancellationProbe(std::move(cancellationProbe))
  {
    try
    {
      m_elapsed.start();
      logDatabaseInitializationTiming(
        m_operationId, m_stage, QStringLiteral("started"), 0, cancellationRequested());
    }
    catch (...)
    {
      // A failed probe or allocation must not affect startup.
    }
  }

  ~DatabaseInitializationStageTimer() noexcept
  {
    if (m_finished)
    {
      return;
    }
    try
    {
      finish(
        cancellationRequested() ? QStringLiteral("cancelled") : QStringLiteral("abandoned"),
        {});
    }
    catch (...)
    {
      // Errors in diagnostics must not change startup cleanup or exceptions.
    }
  }

  DatabaseInitializationStageTimer(const DatabaseInitializationStageTimer&) = delete;
  DatabaseInitializationStageTimer& operator=(const DatabaseInitializationStageTimer&) = delete;

  void complete() noexcept
  {
    finish(QStringLiteral("completed"), {});
  }

  void fail(const QString& detail) noexcept
  {
    finish(QStringLiteral("failed"), detail);
  }

  void cancel(const QString& detail = {}) noexcept
  {
    finish(QStringLiteral("cancelled"), detail);
  }

  bool isActive() const noexcept
  {
    return !m_finished;
  }

private:
  bool cancellationRequested() const noexcept
  {
    if (!m_cancellationProbe)
    {
      return false;
    }
    try
    {
      return m_cancellationProbe();
    }
    catch (...)
    {
      // A diagnostic-only cancellation probe must not escape a noexcept timer path.
      return false;
    }
  }

  void finish(const QString& state, const QString& detail) noexcept
  {
    if (m_finished)
    {
      return;
    }
    m_finished = true;
    logDatabaseInitializationTiming(
      m_operationId, m_stage, state, m_elapsed.elapsed(), cancellationRequested(), detail);
  }

  QString m_operationId;
  QString m_stage;
  std::function<bool()> m_cancellationProbe;
  QElapsedTimer m_elapsed;
  bool m_finished = false;
};

}  // namespace

AppController::GuiHandlerTimer::GuiHandlerTimer(const char* name)
  : m_name(name)
  , m_startMs(awakeUptimeMs())
{}

AppController::GuiHandlerTimer::~GuiHandlerTimer()
{
  const qint64 elapsedMs = awakeUptimeMs() - m_startMs;
  if (elapsedMs <= kGuiHandlerSlowMs)
  {
    return;
  }
  QJsonObject fields;
  fields.insert(QStringLiteral("event"), QStringLiteral("gui_handler_slow"));
  fields.insert(QStringLiteral("name"), QString::fromLatin1(m_name));
  fields.insert(QStringLiteral("ms"), elapsedMs);
  qCWarning(dedup::diagnostics::startup).noquote()
    << QString::fromUtf8(QJsonDocument(fields).toJson(QJsonDocument::Compact));
}

void AppController::DatabaseInitControl::publishWriter(
  const std::shared_ptr<DbWriteCoordinator>& writer)
{
  bool stopWriter = false;
  {
    std::lock_guard lock(mutex);
    writeCoordinator = writer;
    stopWriter = shutdownRequested;
  }
  if (stopWriter && writer != nullptr)
  {
    writer->requestStop();
  }
}

void AppController::DatabaseInitControl::requestShutdown()
{
  static_cast<void>(writerStartupStopSource.request_stop());
  std::shared_ptr<DbWriteCoordinator> writer;
  {
    std::lock_guard lock(mutex);
    shutdownRequested = true;
    writer = writeCoordinator;
  }
  if (writer != nullptr)
  {
    writer->requestStop();
  }
}

bool AppController::DatabaseInitControl::shutdownWasRequested() const
{
  std::lock_guard lock(mutex);
  return shutdownRequested;
}

std::stop_token AppController::DatabaseInitControl::writerStartupStopToken() const noexcept
{
  return writerStartupStopSource.get_token();
}

std::shared_ptr<DbWriteCoordinator> AppController::DatabaseInitControl::publishedWriter() const
{
  std::lock_guard lock(mutex);
  return writeCoordinator;
}

void AppController::DatabaseInitControl::clearWriter()
{
  std::lock_guard lock(mutex);
  writeCoordinator.reset();
}

AppController::AppController(QObject* parent)
  : AppController(parent, ServiceOverrides{})
{}

AppController::AppController(QObject* parent, TrashCapabilityResolver trashCapabilityResolver)
  : AppController(
      parent,
      ServiceOverrides{std::move(trashCapabilityResolver)})
{}

AppController::AppController(QObject* parent, ServiceOverrides services)
  : QObject(parent)
  , m_trashCapabilityResolver(std::move(services.trashCapabilityResolver))
  , m_scopeAuthorizationResolver(std::move(services.scopeAuthorizationResolver))
  , m_trashExecutor(std::move(services.trashExecutor))
  , m_recycleCompletionSoundPlayer(std::move(services.recycleCompletionSoundPlayer))
  , m_trashRecoveryResolver(std::move(services.trashRecoveryResolver))
  , m_trashAcknowledgementResolver(std::move(services.trashAcknowledgementResolver))
  , m_duplicateFilesResolver(std::move(services.duplicateFilesResolver))
  , m_duplicateGroupsResolver(std::move(services.duplicateGroupsResolver))
  , m_duplicateFilesResolverOverridden(static_cast<bool>(m_duplicateFilesResolver))
  , m_duplicateGroupsResolverOverridden(static_cast<bool>(m_duplicateGroupsResolver))
  , m_elevationResolver(std::move(services.elevationResolver))
  , m_sourceVolumeHealthResolver(std::move(services.sourceVolumeHealthResolver))
  , m_databaseStorageMetricsResolver(std::move(services.databaseStorageMetricsResolver))
  , m_databaseRebindResolver(std::move(services.databaseRebindResolver))
  , m_databaseRelocationHelperPath(std::move(services.databaseRelocationHelperPath))
  , m_profileStatePath(
      services.profileStatePath.isEmpty() ? dedup::ProfileStateStore::defaultDatabasePath()
                                          : QFileInfo(services.profileStatePath).absoluteFilePath())
  , m_duplicateGroupModel(
      std::make_unique<AppVariantListModel>(
        QVector<QByteArray>{
          QByteArrayLiteral("key"),
          QByteArrayLiteral("hash"),
          QByteArrayLiteral("hashShort"),
          QByteArrayLiteral("occurrences"),
          QByteArrayLiteral("fileSize"),
          QByteArrayLiteral("fileSizeHuman"),
          QByteArrayLiteral("totalSize"),
          QByteArrayLiteral("totalSizeHuman"),
          QByteArrayLiteral("reclaimableSize"),
          QByteArrayLiteral("reclaimableSizeHuman"),
          QByteArrayLiteral("mediaType"),
          QByteArrayLiteral("mediaLabel"),
          QByteArrayLiteral("dimensions"),
          QByteArrayLiteral("oldest"),
          QByteArrayLiteral("newest"),
          QByteArrayLiteral("oldestHuman"),
          QByteArrayLiteral("newestHuman"),
          QByteArrayLiteral("samplePath"),
          QByteArrayLiteral("sampleName"),
          QByteArrayLiteral("sampleThumbnailId"),
          QByteArrayLiteral("sampleThumbnailVersion"),
          QByteArrayLiteral("groupMarkState"),
          QByteArrayLiteral("exactDuplicateVerified"),
        },
        this))
  , m_selectedFileModel(
      std::make_unique<AppVariantListModel>(
        QVector<QByteArray>{
          QByteArrayLiteral("path"),
          QByteArrayLiteral("name"),
          QByteArrayLiteral("directory"),
          QByteArrayLiteral("previewUrl"),
          QByteArrayLiteral("thumbnailId"),
          QByteArrayLiteral("thumbnailVersion"),
          QByteArrayLiteral("size"),
          QByteArrayLiteral("sizeHuman"),
          QByteArrayLiteral("mediaType"),
          QByteArrayLiteral("mediaLabel"),
          QByteArrayLiteral("width"),
          QByteArrayLiteral("height"),
          QByteArrayLiteral("dimensions"),
          QByteArrayLiteral("created"),
          QByteArrayLiteral("modified"),
          QByteArrayLiteral("accessed"),
          QByteArrayLiteral("oldest"),
          QByteArrayLiteral("newest"),
          QByteArrayLiteral("createdHuman"),
          QByteArrayLiteral("modifiedHuman"),
          QByteArrayLiteral("accessedHuman"),
          QByteArrayLiteral("oldestHuman"),
          QByteArrayLiteral("newestHuman"),
          QByteArrayLiteral("isOldestOccurrence"),
          QByteArrayLiteral("isNewestOccurrence"),
          QByteArrayLiteral("oldestRank"),
          QByteArrayLiteral("oldestConfidence"),
          QByteArrayLiteral("oldestReasons"),
          QByteArrayLiteral("oldestReasonSummary"),
          QByteArrayLiteral("recommendedKeepCandidate"),
          QByteArrayLiteral("exactDuplicateVerified"),
          QByteArrayLiteral("canTrash"),
          QByteArrayLiteral("trashCapability"),
          QByteArrayLiteral("trashEligibilityLabel"),
          QByteArrayLiteral("trashEligibilityReason"),
          QByteArrayLiteral("markedForTrash"),
        },
        this))
  , m_selectedLocationBucketModel(
      std::make_unique<AppVariantListModel>(
        QVector<QByteArray>{
          QByteArrayLiteral("locationKey"),
          QByteArrayLiteral("displayPath"),
          QByteArrayLiteral("totalCount"),
          QByteArrayLiteral("markedCount"),
          QByteArrayLiteral("expanded"),
          QByteArrayLiteral("loading"),
          QByteArrayLiteral("error"),
          QByteArrayLiteral("loadedCount"),
          QByteArrayLiteral("hasMore"),
          QByteArrayLiteral("filePageModel"),
        },
        this))
  , m_directoryIssueModel(
      std::make_unique<AppVariantListModel>(
        QVector<QByteArray>{
          QByteArrayLiteral("id"),
          QByteArrayLiteral("sessionId"),
          QByteArrayLiteral("scope"),
          QByteArrayLiteral("path"),
          QByteArrayLiteral("category"),
          QByteArrayLiteral("categoryLabel"),
          QByteArrayLiteral("reason"),
          QByteArrayLiteral("firstSeen"),
          QByteArrayLiteral("lastSeen"),
          QByteArrayLiteral("occurrenceCount"),
          QByteArrayLiteral("excluded"),
          QByteArrayLiteral("statusLabel"),
        },
        this))
{
  if (!m_trashExecutor)
  {
    m_trashExecutor = [](const TrashService::Request& request) {
      return TrashService::execute(request);
    };
  }
  if (!m_recycleCompletionSoundPlayer)
  {
    m_recycleCompletionSoundPlayer = [] { dedup::playRecycleCompletionChime(); };
  }
  if (!m_trashRecoveryResolver)
  {
    const TrashCapabilityResolver capabilityResolver = m_trashCapabilityResolver;
    m_trashRecoveryResolver = [capabilityResolver](
                                const QString& databasePath,
                                const std::atomic_bool* cancellationToken,
                                std::shared_ptr<DbWriteCoordinator> writeCoordinator) {
      return TrashService::recoverIncompleteOperations(
        databasePath, cancellationToken, std::move(writeCoordinator), capabilityResolver);
    };
  }
  if (!m_trashAcknowledgementResolver)
  {
    const TrashCapabilityResolver capabilityResolver = m_trashCapabilityResolver;
    m_trashAcknowledgementResolver = [capabilityResolver](
                                       const QString& databasePath,
                                       const std::atomic_bool* cancellationToken,
                                       std::shared_ptr<DbWriteCoordinator> writeCoordinator) {
      return TrashService::recoverIncompleteOperations(
        databasePath,
        cancellationToken,
        std::move(writeCoordinator),
        capabilityResolver,
        {},
        TrashService::RecoveryPolicy::AcknowledgeAbsentHistory);
    };
  }
  if (!m_duplicateFilesResolver)
  {
    m_duplicateFilesResolver = [](const DuplicateQueryService::FilesRequest& request) {
      return DuplicateQueryService::loadFiles(request);
    };
  }
  if (!m_duplicateGroupsResolver)
  {
    m_duplicateGroupsResolver = [](const DuplicateQueryService::GroupsRequest& request) {
      return DuplicateQueryService::loadGroups(request);
    };
  }
  m_sourceVolumeHealthResolverOverridden = static_cast<bool>(m_sourceVolumeHealthResolver);
  if (!m_sourceVolumeHealthResolver)
  {
    m_sourceVolumeHealthResolver = [](const QStringList& locators) {
      return dedup::SourceVolumeHealthProbe::queryCached(locators);
    };
  }
  if (!m_databaseStorageMetricsResolver)
  {
    m_databaseStorageMetricsResolver = [](const QString& databasePath) {
      const QString directory = databasePath.isEmpty()
                                  ? QString()
                                  : QFileInfo(databasePath).absolutePath();
      QStorageInfo storage(directory);
      storage.refresh();
      return DatabaseStorageMetricsSnapshot{
        .available = storage.isValid() && storage.isReady(),
        .filesystem = storage.isValid() ? QString::fromLatin1(storage.fileSystemType())
                                        : QString(),
        .freeBytes = storage.isValid() && storage.isReady()
                       ? qMax<qint64>(0, storage.bytesAvailable())
                       : -1,
      };
    };
  }
  if (!m_databaseRebindResolver)
  {
    m_databaseRebindResolver = [](
                                DatabaseManager& database,
                                const QString& databasePath,
                                QString* errorMessage) {
      return database.rebindDatabasePath(databasePath, errorMessage);
    };
  }
  DuplicateQueryService::cleanupStaleLocationManifests();
  DuplicateQueryService::cleanupStaleGroupsSummaries();
  loadCacheVerificationState();
  m_recycleCompletionSoundEnabled =
    QSettings().value(QStringLiteral("Notifications/RecycleCompletionSound"), true).toBool();
  m_themeMode = applySavedThemeModeFromSettings();
  m_hashDuringDiscoveryEnabled =
    QSettings().value(QStringLiteral("Scan/HashDuringDiscovery"), false).toBool();
  {
    const QVariant savedMinimumFreeBytes =
      QSettings().value(QStringLiteral("Storage/MinimumFreeDiskSpaceBytes"));
    bool parsedMinimumFreeBytes = false;
    const qint64 loadedMinimumFreeBytes =
      savedMinimumFreeBytes.toLongLong(&parsedMinimumFreeBytes);
    m_minimumFreeDiskSpaceBytes =
      parsedMinimumFreeBytes
        ? dedup::DurableScanState::clampDatabaseFreeSpaceReserveBytes(loadedMinimumFreeBytes)
        : dedup::kDatabaseFreeSpaceReserveBytes;
    dedup::DurableScanState::setDatabaseFreeSpaceReserveBytes(m_minimumFreeDiskSpaceBytes);
  }
  loadScanCacheResetReviewState();
  m_resourceGovernor = std::make_shared<dedup::ResourceGovernor>();
  m_workScheduler = std::make_shared<dedup::WorkScheduler>();
  m_databaseReadCoordinator = std::make_shared<DatabaseReadCoordinator>();
  m_databaseReadBarrierSession = std::make_shared<DatabaseReadBarrierSession>();
  m_scanProgressMailbox = std::make_unique<dedup::ProgressMailbox<ScanProgress>>(
    *this,
    [this](const quint64 scanGeneration, ScanProgress progress) {
      handleScanProgress(std::move(progress), scanGeneration);
    },
    0,
    +[](ScanProgress& pending, ScanProgress&& next) noexcept {
      if (pending.operationId != next.operationId || pending.dataEpoch != next.dataEpoch)
      {
        // A packet from another operation replaces the pending one outright. The consumer still
        // checks the operation and epoch before using it.
        pending = std::move(next);
        if (pending.candidatePlanInvalidated
            || pending.uniqueChecked.dataEpoch != pending.dataEpoch
            || (pending.candidatePlanGeneration > 0
                && pending.uniqueChecked.generation != pending.candidatePlanGeneration))
        {
          pending.uniqueChecked = {};
        }
        return;
      }
      // Don't lose a pause acknowledgement. A newer packet can arrive while the worker is still
      // leaving the paused slot, and the controller needs the marker to go from Pausing to Paused.
      const bool pendingPauseAcknowledgement =
        isPauseAcknowledgementStage(pending.stage);
      const bool nextPauseAcknowledgement = isPauseAcknowledgementStage(next.stage);
      const bool nextIsPreparedTelemetry = !next.activeDirectoryIssuesAuthoritative;
      const bool nextHasEmptyBreakdown =
        next.scopeProgress.isEmpty() && next.volumeProgress.isEmpty();
      const bool pendingHasVersionedBreakdown = pending.durableBreakdownRevision > 0;
      const bool nextHasVersionedBreakdown = next.durableBreakdownRevision > 0;
      const bool nextVersionedBreakdownCandidate =
        nextHasVersionedBreakdown && next.directoriesSnapshotAuthoritative;
      const bool nextVersionedBreakdownRejected =
        nextHasVersionedBreakdown && !next.directoriesSnapshotAuthoritative;
      // Revision zero means no breakdown had been committed yet. A Head packet, or one with a saved
      // directory snapshot, can still supply an unversioned breakdown. A Prepared packet without
      // that snapshot only counts while nothing is committed.
      const bool nextUnversionedBreakdownCandidate =
        !nextHasVersionedBreakdown
        && (next.directoriesSnapshotAuthoritative
            || !nextIsPreparedTelemetry
            || (nextPauseAcknowledgement && !nextHasEmptyBreakdown));
      const bool nextBreakdownCandidate =
        nextVersionedBreakdownCandidate || nextUnversionedBreakdownCandidate;
      // Once a versioned snapshot is pending, a packet with an unknown, older or equal revision
      // can't replace it, even with newer telemetry. A Prepared packet with revision zero does not
      // clear the committed arrays.
      const bool preserveVersionedBreakdown =
        nextVersionedBreakdownRejected
        || (pendingHasVersionedBreakdown
            && (!nextVersionedBreakdownCandidate
                || next.durableBreakdownRevision <= pending.durableBreakdownRevision));
      // Prepared packets and pause acknowledgements don't replace the last committed Head
      // breakdown. Pause packets set the issue-authority flag to true by default, so check the
      // stage separately. An empty packet after an acknowledgement must not clear the breakdown
      // while the worker finishes.
      const bool preserveBreakdownForNext =
        preserveVersionedBreakdown
        || (nextIsPreparedTelemetry
            && !next.directoriesSnapshotAuthoritative
            && !nextHasVersionedBreakdown)
        || ((nextPauseAcknowledgement || pendingPauseAcknowledgement)
            && nextHasEmptyBreakdown
            && (!nextVersionedBreakdownCandidate
                || !pendingHasVersionedBreakdown
                || next.durableBreakdownRevision <= pending.durableBreakdownRevision));
      const bool nextBreakdownAccepted =
        !nextVersionedBreakdownRejected
        && !preserveBreakdownForNext
        && nextBreakdownCandidate
        && (!pendingHasVersionedBreakdown
            || (nextVersionedBreakdownCandidate
                && next.durableBreakdownRevision > pending.durableBreakdownRevision));
      const bool preserveHeadPhaseForNext =
        (nextIsPreparedTelemetry || nextPauseAcknowledgement)
        && pending.phase != dedup::ScanPhase::Idle;
      const QString preservedPauseAcknowledgementStage =
        pendingPauseAcknowledgement && !nextPauseAcknowledgement ? pending.stage : QString{};
      const auto carryPendingPlanInvalidation = [&pending, &next]() noexcept {
        if (!pending.candidatePlanInvalidated)
        {
          return false;
        }
        if (pending.candidatePlanGeneration > 0
            && next.candidatePlanGeneration > pending.candidatePlanGeneration)
        {
          // A new generation replaces the plan even if this packet doesn't carry the session-wide
          // count yet.
          return false;
        }
        // A newer session-wide generation is a new plan and clears the old marker. Packets without
        // a generation (unversioned/Prepared) may still belong to the old one, so they keep it.
        return !next.candidatePlanCountSessionWide
               || !pending.candidatePlanCountSessionWide
               || next.candidatePlanGeneration <= 0
               || pending.candidatePlanGeneration <= 0
               || next.candidatePlanGeneration <= pending.candidatePlanGeneration;
      };
      // A discovery packet with processed at zero can replace one that had a count. Keep the plan
      // and take everything else from the latest packet.
      const ScanPlanSnapshot pendingPlan = scanPlanSnapshot(pending);
      const ScanUniqueCheckedSnapshot priorUniqueChecked = pending.uniqueChecked;
      ScanUniqueCheckedSnapshot mergedUniqueChecked = priorUniqueChecked;
      if (pending.operationId == next.operationId && pending.dataEpoch == next.dataEpoch
          && !next.candidatePlanInvalidated
          && (next.candidatePlanGeneration <= 0
              || next.uniqueChecked.generation == next.candidatePlanGeneration)
          && next.uniqueChecked.dataEpoch == next.dataEpoch)
      {
        // A Prepared packet can have older event telemetry but a newer committed receipt. The
        // receipt has its own revision, so don't drop it because the file-event count is lower.
        (void)mergeScanUniqueCheckedSnapshot(mergedUniqueChecked, next.uniqueChecked);
      }
      const bool carryInvalidation = carryPendingPlanInvalidation();
      const qint64 priorProcessed = pending.processed;
      const qint64 priorProcessedBaseline = pending.processedBaseline;
      const bool priorProcessedBaselineKnown = pending.processedBaselineKnown;
      const qint64 priorChecked = checkedCountWithBaseline(
        priorProcessed,
        priorProcessedBaselineKnown ? priorProcessedBaseline : 0);
      const qint64 nextChecked = checkedCountWithBaseline(
        next.processed,
        next.processedBaselineKnown ? next.processedBaseline : 0);
      const bool nextTelemetryIsOlder =
        pending.telemetryRevision != 0
        && (next.telemetryRevision == 0
            || next.telemetryRevision < pending.telemetryRevision);
      const auto canCarryHigherCheckedProgress =
        [&pending,
         &next,
         pendingPauseAcknowledgement,
         nextPauseAcknowledgement,
         priorChecked,
         nextChecked]() noexcept {
        // A Prepared slot's progress counts as a high-water mark only within the same operation and
        // plan. After a cancellation, finalization or invalidation the latest packet describes the
        // new state, and discarded work must not come back.
        if (pending.operationId != next.operationId
            || pending.dataEpoch != next.dataEpoch
            || pending.candidatePlanInvalidated
            || next.candidatePlanInvalidated
            || pending.candidatePlanGeneration != next.candidatePlanGeneration
            || pending.candidatePlanCountSessionWide != next.candidatePlanCountSessionWide
            || pending.plannedTotalFinal != next.plannedTotalFinal
            || (pending.plannedTotalFinal
                && pending.plannedTotal != next.plannedTotal)
            || (pending.plannedTotalFinal
                && qMax(priorChecked, nextChecked)
                     > qMax<qint64>(0, pending.plannedTotal))
            || (next.plannedTotalFinal
                && qMax(priorChecked, nextChecked)
                     > qMax<qint64>(0, next.plannedTotal))
            || pending.processedBaselineKnown != next.processedBaselineKnown
            || (pending.processedBaselineKnown
                && pending.processedBaseline != next.processedBaseline)
            || pending.phase == dedup::ScanPhase::Cancelling
            || pending.phase == dedup::ScanPhase::Finalizing
            || next.phase == dedup::ScanPhase::Cancelling
            || next.phase == dedup::ScanPhase::Finalizing
            || pendingPauseAcknowledgement
            || nextPauseAcknowledgement
            || pending.rollingPreparedSlotStateCode == dedup::RollingSlotState::Returning
            || pending.rollingPreparedSlotStateCode == dedup::RollingSlotState::Aborted
            || next.rollingPreparedSlotStateCode == dedup::RollingSlotState::Returning
            || next.rollingPreparedSlotStateCode == dedup::RollingSlotState::Aborted
            || pending.rollingPreparedSlotState == QStringLiteral("returning")
            || pending.rollingPreparedSlotState == QStringLiteral("aborted")
            || next.rollingPreparedSlotState == QStringLiteral("returning")
            || next.rollingPreparedSlotState == QStringLiteral("aborted"))
        {
          return false;
        }
        return true;
      };
      const bool carryHigherCheckedProgress =
        priorChecked > nextChecked && canCarryHigherCheckedProgress();
      const bool carryNextHigherCheckedProgress =
        nextChecked > priorChecked && canCarryHigherCheckedProgress();
      const qint64 carriedProcessed = carryNextHigherCheckedProgress
                                         ? next.processed
                                         : priorProcessed;
      const qint64 carriedProcessedBaseline = carryNextHigherCheckedProgress
                                                 ? next.processedBaseline
                                                 : priorProcessedBaseline;
      const bool carriedProcessedBaselineKnown = carryNextHigherCheckedProgress
                                                   ? next.processedBaselineKnown
                                                   : priorProcessedBaselineKnown;
      const qint64 carriedChecked = carryNextHigherCheckedProgress
                                      ? nextChecked
                                      : priorChecked;
      const qint64 priorValidatedCandidates = pending.validatedCandidates;
      const qint64 priorReusedHashes = pending.reusedHashes;
      const qint64 priorContentHashedFiles = pending.contentHashedFiles;
      const qint64 priorContentHashedBytes = pending.contentHashedBytes;
      const qint64 priorDatabaseWaitMs = pending.databaseWaitMs;
      const qint64 priorStageRowsCommitted = pending.stageRowsCommitted;
      const bool priorCommittedResultsAvailable = pending.committedResultsAvailable;
      const quint64 priorCommittedResultsGeneration = pending.committedResultsGeneration;
      const qint64 nextValidatedCandidates = next.validatedCandidates;
      const qint64 nextReusedHashes = next.reusedHashes;
      const qint64 nextContentHashedFiles = next.contentHashedFiles;
      const qint64 nextContentHashedBytes = next.contentHashedBytes;
      const qint64 nextDatabaseWaitMs = next.databaseWaitMs;
      const qint64 nextStageRowsCommitted = next.stageRowsCommitted;
      const bool nextCommittedResultsAvailable = next.committedResultsAvailable;
      const quint64 nextCommittedResultsGeneration = next.committedResultsGeneration;
      if (!nextTelemetryIsOlder)
      {
        const qint64 pendingDirectoriesCompleted = pending.directoriesCompleted;
        const qint64 pendingDirectoriesPending = pending.directoriesPending;
        const bool pendingDirectoriesAuthoritative =
          pending.directoriesSnapshotAuthoritative;
        const quint64 pendingBreakdownRevision = pending.durableBreakdownRevision;
        const bool pendingBreakdownHasSnapshot =
          pendingBreakdownRevision > 0 || pendingDirectoriesAuthoritative
          || !pending.scopeProgress.isEmpty() || !pending.volumeProgress.isEmpty();
        const qint64 pendingActiveDirectoryIssues = pending.activeDirectoryIssues;
        const bool pendingActiveDirectoryIssuesAuthoritative =
          pending.activeDirectoryIssuesAuthoritative;
        const qint64 pendingCommitDurationMs = pending.rollingCommitDurationMs;
        const qint64 pendingCommitOverlapMs = pending.rollingCommitOverlapMs;
        const bool pendingCommitMetricsAuthoritative =
          pending.rollingCommitMetricsAuthoritative;
        const bool pendingCommitMetricsValid = pending.rollingCommitMetricsValid;
        const qint64 pendingLastCompletedHeadSlotSequence =
          pending.rollingLastCompletedHeadSlotSequence;
        const dedup::ScanPhase pendingPhase = pending.phase;
        QVector<ScanScopeProgress> pendingScopeProgress = std::move(pending.scopeProgress);
        QVector<ScanVolumeProgress> pendingVolumeProgress = std::move(pending.volumeProgress);
        pending = std::move(next);
        if (!pending.rollingCommitMetricsAuthoritative)
        {
          // A Prepared packet is not a new Head commit. Keep the earlier commit sample and its
          // authority flag in case the pending Head packet hasn't reached the controller yet.
          pending.rollingCommitMetricsAuthoritative = pendingCommitMetricsAuthoritative;
          pending.rollingCommitDurationMs = pendingCommitDurationMs;
          pending.rollingCommitOverlapMs = pendingCommitOverlapMs;
          pending.rollingCommitMetricsValid = pendingCommitMetricsValid;
          pending.rollingLastCompletedHeadSlotSequence =
            pendingLastCompletedHeadSlotSequence;
        }
        pending.candidatePlanInvalidated =
          pending.candidatePlanInvalidated || carryInvalidation;
        mergeScanPlanSnapshot(pending, pendingPlan);
        if (preserveHeadPhaseForNext)
        {
          pending.phase = pendingPhase;
        }
        if ((!nextBreakdownAccepted || !next.directoriesSnapshotAuthoritative)
            && pendingDirectoriesAuthoritative)
        {
          pending.directoriesCompleted = pendingDirectoriesCompleted;
          pending.directoriesPending = pendingDirectoriesPending;
          pending.directoriesSnapshotAuthoritative = true;
        }
        // A Prepared packet can replace a Head packet without carrying issue counts. Keep the last
        // committed ones.
        if (!pending.activeDirectoryIssuesAuthoritative
            && pendingActiveDirectoryIssuesAuthoritative
            && pendingActiveDirectoryIssues >= 0)
        {
          pending.activeDirectoryIssues = pendingActiveDirectoryIssues;
          pending.activeDirectoryIssuesAuthoritative = true;
        }
        // A Prepared snapshot can't replace the last committed discovery breakdown, or the status
        // strip flips between its per-volume and compact layouts at every slot boundary.
        if (preserveBreakdownForNext
            && (pendingBreakdownHasSnapshot || !pendingScopeProgress.isEmpty()))
        {
          pending.scopeProgress = std::move(pendingScopeProgress);
        }
        if (preserveBreakdownForNext
            && (pendingBreakdownHasSnapshot || !pendingVolumeProgress.isEmpty()))
        {
          pending.volumeProgress = std::move(pendingVolumeProgress);
        }
        if (preserveBreakdownForNext && pendingBreakdownRevision > 0)
        {
          pending.durableBreakdownRevision = pendingBreakdownRevision;
          pending.directoriesSnapshotAuthoritative = pendingDirectoriesAuthoritative;
        }
        if (!preservedPauseAcknowledgementStage.isEmpty())
        {
          pending.stage = preservedPauseAcknowledgementStage;
        }
      }
      pending.uniqueChecked = pending.candidatePlanInvalidated
        ? ScanUniqueCheckedSnapshot{} : mergedUniqueChecked;
      if (pending.uniqueChecked.authoritative && pending.candidatePlanGeneration > 0
          && pending.uniqueChecked.generation != pending.candidatePlanGeneration)
      {
        pending.uniqueChecked = priorUniqueChecked.generation == pending.candidatePlanGeneration
          ? priorUniqueChecked : ScanUniqueCheckedSnapshot{};
      }
      if (carryHigherCheckedProgress || carryNextHigherCheckedProgress)
      {
        // Keep the highest accepted checked count and take phase, wait and revision from the latest
        // packet. ProgressMailbox has already checked the epoch, and the checks above keep a
        // Prepared packet from crossing an invalidation, cancellation or finalization.
        pending.processed = static_cast<int>(carriedProcessed);
        pending.processedBaseline = carriedProcessedBaseline;
        pending.processedBaselineKnown = carriedProcessedBaselineKnown;
        pending.total = qMax(pending.total, static_cast<int>(carriedProcessed));
        if (!pending.plannedTotalFinal)
        {
          pending.discoveredCandidates = qMax(pending.discoveredCandidates, carriedChecked);
          pending.plannedTotal = qMax(pending.plannedTotal, carriedChecked);
        }
        pending.remainingKnown = qMax<qint64>(
          0, pending.plannedTotal - carriedChecked);
        pending.validatedCandidates = qMax(
          pending.validatedCandidates,
          carryNextHigherCheckedProgress ? nextValidatedCandidates
                                          : priorValidatedCandidates);
        pending.reusedHashes = qMax(
          pending.reusedHashes,
          carryNextHigherCheckedProgress ? nextReusedHashes : priorReusedHashes);
        pending.contentHashedFiles = qMax(
          pending.contentHashedFiles,
          carryNextHigherCheckedProgress ? nextContentHashedFiles
                                          : priorContentHashedFiles);
        pending.contentHashedBytes = qMax(
          pending.contentHashedBytes,
          carryNextHigherCheckedProgress ? nextContentHashedBytes
                                          : priorContentHashedBytes);
        pending.databaseWaitMs = qMax(
          pending.databaseWaitMs,
          carryNextHigherCheckedProgress ? nextDatabaseWaitMs : priorDatabaseWaitMs);
        pending.stageRowsCommitted = qMax(
          pending.stageRowsCommitted,
          carryNextHigherCheckedProgress ? nextStageRowsCommitted
                                          : priorStageRowsCommitted);
        pending.committedResultsAvailable = pending.committedResultsAvailable
                                            || (carryNextHigherCheckedProgress
                                                ? nextCommittedResultsAvailable
                                                : priorCommittedResultsAvailable);
        pending.committedResultsGeneration = qMax(
          pending.committedResultsGeneration,
          carryNextHigherCheckedProgress ? nextCommittedResultsGeneration
                                          : priorCommittedResultsGeneration);
      }
    });

  connect(
    &m_databaseInitWatcher,
    &QFutureWatcher<DatabaseInitResult>::finished,
    this,
    &AppController::onDatabaseInitializationFinished);

  // canRequestScanStart depends on state from several subsystems, and QML only re-reads it when its
  // own notifier fires. Forward every change. Database init and scope saving can enable the action
  // while the coordinator stays Idle.
  const auto notifyScanStartAvailability = [this]() { emit scanStartStateChanged(); };
  connect(
    this,
    &AppController::enabledScopesChanged,
    this,
    notifyScanStartAvailability);
  connect(
    this,
    &AppController::databaseInitializingChanged,
    this,
    notifyScanStartAvailability);
  connect(this, &AppController::scanningChanged, this, notifyScanStartAvailability);
  connect(this, &AppController::scanStateChanged, this, notifyScanStartAvailability);
  connect(
    this,
    &AppController::scanIndexResetStateChanged,
    this,
    notifyScanStartAvailability);
  connect(
    this,
    &AppController::scanCacheResetReviewChanged,
    this,
    notifyScanStartAvailability);
  connect(
    this,
    &AppController::trashOperationInProgressChanged,
    this,
    notifyScanStartAvailability);
  connect(
    this,
    &AppController::minimumFreeDiskSpaceChanged,
    this,
    &AppController::databaseStorageChanged);
  connect(
    this,
    &AppController::databaseStorageChanged,
    this,
    [this]() {
      if (m_scanning)
      {
        emit scanPauseStateChanged();
      }
    });
  connect(
    this,
    &AppController::databaseStorageChanged,
    this,
    notifyScanStartAvailability);
  connect(this, &AppController::shutdownStateChanged, this, notifyScanStartAvailability);

  // cacheVerificationCanStart depends on database, scope, scan, Trash, storage and shutdown state.
  // Notify on each change, or QML keeps the false value from startup after the database writer is
  // ready.
  const auto notifyCacheVerificationAvailability = [this]() {
    emit cacheVerificationChanged();
  };
  connect(this, &AppController::scopesChanged, this, notifyCacheVerificationAvailability);
  connect(
    this,
    &AppController::databaseInitializingChanged,
    this,
    notifyCacheVerificationAvailability);
  connect(this, &AppController::scanningChanged, this, notifyCacheVerificationAvailability);
  connect(this, &AppController::scanStateChanged, this, notifyCacheVerificationAvailability);
  connect(
    this,
    &AppController::scanIndexResetStateChanged,
    this,
    notifyCacheVerificationAvailability);
  connect(
    this,
    &AppController::trashOperationInProgressChanged,
    this,
    notifyCacheVerificationAvailability);
  connect(
    this,
    &AppController::databaseStorageChanged,
    this,
    notifyCacheVerificationAvailability);
  connect(this, &AppController::shutdownStateChanged, this, notifyCacheVerificationAvailability);
  connect(
    &m_scanIndexResetWatcher,
    &QFutureWatcher<ScanIndexResetResult>::finished,
    this,
    &AppController::onScanIndexResetFinished);
  connect(
    &m_databaseCandidateWatcher,
    &QFutureWatcher<DatabaseCandidateResult>::finished,
    this,
    &AppController::onDatabaseCandidateValidationFinished);
  connect(
    &m_databaseStorageWatcher,
    &QFutureWatcher<DatabaseStorageOperationResult>::finished,
    this,
    &AppController::onDatabaseStorageOperationFinished);
  connect(
    &m_databaseStorageMetricsWatcher,
    &QFutureWatcher<DatabaseStorageMetricsProbeResult>::finished,
    this,
    &AppController::onDatabaseStorageMetricsProbeFinished);
  connect(
    &m_storageDiagnosticsWatcher,
    &QFutureWatcher<StorageDiagnosticsLoadResult>::finished,
    this,
    &AppController::onStorageDiagnosticsFinished);
  connect(
    &m_storageMaintenanceWatcher,
    &QFutureWatcher<StorageMaintenanceOperationResult>::finished,
    this,
    &AppController::onStorageOptimizationFinished);
  const auto notifyStorageMaintenance = [this]() { emit storageMaintenanceChanged(); };
  // scanStateChanged arrives through scanStartStateChanged and cacheVerificationChanged below.
  connect(this, &AppController::scanStartStateChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::scanIndexResetStateChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::cacheVerificationChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::trashRecoveryStateChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::trashOperationInProgressChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::backgroundCleanupInProgressChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::duplicateGroupsLoadStateChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::selectedFilesChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::selectedGroupDetailsStateChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::selectedGroupLocationsChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::directoryIssuesChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::directoryIssuesChanged, this, [this]() {
    invalidateStorageRetention();
    m_storageCleanupObserved = false;
    emit storageDiagnosticsChanged();
  });
  connect(this, &AppController::databaseStorageChanged, this, notifyStorageMaintenance);
  connect(this, &AppController::shutdownStateChanged, this, notifyStorageMaintenance);
  // canRefreshStorageDiagnostics also depends on these signals. Without them an open Cache Health
  // window misses changes from a scan, storage operation, initialization or shutdown.
  const auto notifyStorageDiagnosticsAvailability = [this]() {
    emit storageDiagnosticsChanged();
  };
  connect(
    this,
    &AppController::databaseInitializingChanged,
    this,
    notifyStorageDiagnosticsAvailability);
  connect(
    this,
    &AppController::storageMaintenanceChanged,
    this,
    notifyStorageDiagnosticsAvailability);
  connect(
    this,
    &AppController::shutdownStateChanged,
    this,
    notifyStorageDiagnosticsAvailability);
  m_databaseStorageMetricsTimer.setSingleShot(true);
  connect(
    &m_databaseStorageMetricsTimer,
    &QTimer::timeout,
    this,
    &AppController::startDatabaseStorageMetricsProbe);
  m_databaseStorageMetricsStaleTimer.setSingleShot(true);
  connect(&m_databaseStorageMetricsStaleTimer, &QTimer::timeout, this, [this]() {
    if (!m_controlledShutdownRequested && !m_scanCacheResetDrainActive
        && !m_scanCacheResetReinitializationPending
        && m_databaseStorageMetricsWatcher.isRunning() && m_databaseFreeBytes >= 0)
    {
      m_databaseFreeBytes = -1;
      emit databaseStorageChanged();
    }
  });
  connect(
    &m_sourceVolumeHealthWatcher,
    &QFutureWatcher<AppController::SourceVolumeHealthProbeControllerResult>::finished,
    this,
    &AppController::onSourceVolumeHealthProbeFinished);

  connect(
    &m_scanWatcher, &QFutureWatcher<ScanResult>::finished, this, &AppController::onScanFinished);
  connect(
    &m_trashMoveWatcher,
    &QFutureWatcher<TrashMoveResult>::finished,
    this,
    &AppController::onMoveMarkedToTrashFinished);
  connect(
    &m_trashRecoveryWatcher,
    &QFutureWatcher<TrashService::RecoveryResult>::finished,
    this,
    &AppController::onTrashRecoveryFinished);
  connect(
    &m_backgroundCleanupWatcher,
    &QFutureWatcher<BackgroundCleanupResult>::finished,
    this,
    &AppController::onBackgroundStaleCleanupFinished);
  connect(
    &m_manualCacheVerificationRunWatcher,
    &QFutureWatcher<ManualCacheVerificationRunOperationResult>::finished,
    this,
    &AppController::onManualCacheVerificationRunReserved);
  connect(
    &m_cacheHealthSummaryWatcher,
    &QFutureWatcher<CacheHealthSummaryLoadResult>::finished,
    this,
    &AppController::onCacheHealthSummaryFinished);
  connect(
    &m_selectedFilesLoadWatcher,
    &QFutureWatcher<SelectedFilesLoadResult>::finished,
    this,
    &AppController::onSelectedFilesLoadFinished);
  connect(
    &m_selectedLocationIndexWatcher,
    &QFutureWatcher<SelectedLocationIndexResult>::finished,
    this,
    &AppController::onSelectedLocationIndexFinished);
  connect(
    &m_selectedLocationPageWatcher,
    &QFutureWatcher<SelectedLocationPageResult>::finished,
    this,
    &AppController::onSelectedLocationPageFinished);
  m_shellOpenThreadPool.setMaxThreadCount(2);
  m_shellOpenThreadPool.setExpiryTimeout(30 * 1000);
  connect(
    &m_duplicateGroupsLoadWatcher,
    &QFutureWatcher<DuplicateGroupsLoadResult>::finished,
    this,
    &AppController::onDuplicateGroupsLoadFinished);
  connect(
    &m_partialResultsRefreshWatcher,
    &QFutureWatcher<PartialResultsRefreshResult>::finished,
    this,
    &AppController::onPartialResultsRefreshFinished);
  // This timer sets the pace for the UI and diagnostics. Direct snapshot requests have a one-second
  // guard. Timer callbacks skip it, or a slightly early wake would drop every other heartbeat.
  m_scanPlateauHeartbeatTimer.setTimerType(Qt::PreciseTimer);
  m_scanPlateauHeartbeatTimer.setInterval(1000);
  connect(
    &m_scanPlateauHeartbeatTimer,
    &QTimer::timeout,
    this,
    [this]() {
      if (!m_scanning)
      {
        return;
      }
      // Worker packets can come faster than this and are merged here, so counters and rate update
      // once a second. The tick also drops a stale rate while a native call or a write is still
      // running.
      if (m_scanLifecycleTimer.isValid())
      {
        const qint64 elapsedMs = qMax<qint64>(
          m_scanElapsedMs, m_scanLifecycleTimer.nsecsElapsed() / 1'000'000);
        if (elapsedMs != m_scanElapsedMs)
        {
          m_scanElapsedMs = elapsedMs;
          m_scanProgressUiNotificationPending = true;
        }
      }
      if (m_scanDiscoveryRecentlyMoved && m_scanDiscoveryLastMovedAtMs > 0
          && QDateTime::currentMSecsSinceEpoch() - m_scanDiscoveryLastMovedAtMs
               >= kRecentScanDiscoveryMovementWindowMs)
      {
        clearRecentScanDiscoveryMovement();
      }
      flushScanProgressUi(true);
      // Read-only: a stalled native call may still be running on a worker thread. Only the small
      // status variants are rebuilt.
      applyScanProgressBreakdown(m_lastScanScopeProgress, m_lastScanVolumeProgress);
      emit scanPlateauDiagnosticsChanged();
    });
  // GUI stall probe, ticking every 250 ms. A gap over one second means the event loop was blocked
  // or starved and logs one warning with its length. The GUI-thread CPU time in the warning tells
  // busy stalls from blocked or suspended ones, and debugger breaks are ignored. Qt sends one
  // timeout after an overrun, so one stall is one line. The first tick only arms the probe, because
  // time before the event loop (QML load) is startup.
  m_guiStallProbeTimer.setInterval(kGuiStallProbeIntervalMs);
  connect(&m_guiStallProbeTimer, &QTimer::timeout, this, [this]() {
    recordGuiStallProbeSample(awakeUptimeMs(), currentThreadCpuMs(), isDebuggerAttached());
  });
  m_guiStallProbeTimer.start();
  connect(
    &m_excludedScopePruneWatcher,
    &QFutureWatcher<ScopeCachePruneResult>::finished,
    this,
    &AppController::onExcludedScopeCachePruneFinished);
  connect(
    &m_bulkMarkWatcher,
    &QFutureWatcher<BulkMarkResult>::finished,
    this,
    &AppController::onBulkMarkLoadFinished);
  connect(
    &m_directoryIssuesLoadWatcher,
    &QFutureWatcher<DirectoryIssuesLoadResult>::finished,
    this,
    &AppController::onDirectoryIssuesLoadFinished);
  connect(
    &m_directoryIssueCountWatcher,
    &QFutureWatcher<DirectoryIssueCountLoadResult>::finished,
    this,
    &AppController::onDirectoryIssueCountFinished);
  connect(
    &m_directoryIssueExclusionPreviewWatcher,
    &QFutureWatcher<DirectoryIssueExclusionPreviewResult>::finished,
    this,
    &AppController::onDirectoryIssueExclusionPreviewFinished);
  connect(
    &m_directoryIssueClearWatcher,
    &QFutureWatcher<DirectoryIssueClearResult>::finished,
    this,
    &AppController::onDirectoryIssueClearFinished);
  connect(
    &m_directoryIssueRetryWatcher,
    &QFutureWatcher<DirectoryIssueRetryControllerResult>::finished,
    this,
    &AppController::onDirectoryIssueRetryFinished);
  connect(
    &m_excludedWorkRepairWatcher,
    &QFutureWatcher<ExcludedWorkRepairControllerResult>::finished,
    this,
    &AppController::onExcludedWorkRepairFinished);
  m_controlledShutdownTimer.setInterval(50);
  connect(
    &m_controlledShutdownTimer,
    &QTimer::timeout,
    this,
    &AppController::advanceControlledShutdown);
  connect(
    this,
    &AppController::scanningChanged,
    this,
    [this]() {
      notifyDirectoryIssueActionsAllowedChanged();
      if (!m_scanning)
      {
        requestDirectoryIssueCountRefresh();
        if (m_cacheHealthSummaryRefreshPending)
        {
          requestCacheHealthSummary();
        }
      }
    });
  connect(
    this,
    &AppController::scanIndexResetStateChanged,
    this,
    [this]() {
      notifyDirectoryIssueActionsAllowedChanged();
      if (!m_scanIndexResetRequired && !m_scanIndexResetInProgress)
      {
        requestDirectoryIssueCountRefresh();
      }
    });
  const auto notifyShutdownState = [this]() {
    if (m_controlledShutdownRequested)
    {
      advanceControlledShutdown();
      return;
    }
    emit shutdownStateChanged();
  };
  connect(this, &AppController::scanningChanged, this, notifyShutdownState);
  connect(this, &AppController::databaseInitializingChanged, this, notifyShutdownState);
  connect(this, &AppController::scanIndexResetStateChanged, this, notifyShutdownState);
  connect(this, &AppController::trashOperationInProgressChanged, this, notifyShutdownState);
  connect(this, &AppController::trashRecoveryStateChanged, this, notifyShutdownState);
  connect(this, &AppController::databaseStorageChanged, this, notifyShutdownState);
  connect(this, &AppController::directoryIssueActionsAllowedChanged, this, notifyShutdownState);
  connect(
    &m_databaseStorageMetricsWatcher,
    &QFutureWatcher<DatabaseStorageMetricsProbeResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_excludedScopePruneWatcher,
    &QFutureWatcher<ScopeCachePruneResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_excludedWorkRepairWatcher,
    &QFutureWatcher<ExcludedWorkRepairControllerResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_sourceVolumeHealthWatcher,
    &QFutureWatcher<AppController::SourceVolumeHealthProbeControllerResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_directoryIssuesLoadWatcher,
    &QFutureWatcher<DirectoryIssuesLoadResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_directoryIssueCountWatcher,
    &QFutureWatcher<DirectoryIssueCountLoadResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_directoryIssueExclusionPreviewWatcher,
    &QFutureWatcher<DirectoryIssueExclusionPreviewResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_directoryIssueClearWatcher,
    &QFutureWatcher<DirectoryIssueClearResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_directoryIssueRetryWatcher,
    &QFutureWatcher<DirectoryIssueRetryControllerResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_selectedFilesLoadWatcher,
    &QFutureWatcher<SelectedFilesLoadResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_selectedLocationIndexWatcher,
    &QFutureWatcher<SelectedLocationIndexResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_selectedLocationPageWatcher,
    &QFutureWatcher<SelectedLocationPageResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_duplicateGroupsLoadWatcher,
    &QFutureWatcher<DuplicateGroupsLoadResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_partialResultsRefreshWatcher,
    &QFutureWatcher<PartialResultsRefreshResult>::finished,
    this,
    notifyShutdownState);
  connect(
    &m_bulkMarkWatcher,
    &QFutureWatcher<BulkMarkResult>::finished,
    this,
    notifyShutdownState);
  connect(
    this,
    &AppController::trashOperationInProgressChanged,
    this,
    &AppController::notifyDirectoryIssueActionsAllowedChanged);
  connect(
    this,
    &AppController::trashRecoveryStateChanged,
    this,
    &AppController::notifyDirectoryIssueActionsAllowedChanged);
  connect(
    this,
    &AppController::storageMaintenanceChanged,
    this,
    [this, lastAllowed = directoryIssueActionsAllowed()]() mutable {
      const bool allowed = directoryIssueActionsAllowed();
      if (allowed != lastAllowed)
      {
        // Shutdown/storage diagnostics depend on this too. Update before notifying to break the
        // signal cycle.
        lastAllowed = allowed;
        notifyDirectoryIssueActionsAllowedChanged();
      }
    });
  connect(
    this,
    &AppController::excludedScopesChanged,
    this,
    [this]() {
      invalidatePendingScanStart(
        QStringLiteral("Scan configuration changed while the scan was being prepared."));
      m_excludedWorkRepairReadySessionId = 0;
      m_excludedWorkRepairReadyDigest.clear();
      m_directoryIssueRecoveryReadySessionId = 0;
      m_excludedWorkRepairError.clear();
      requestDirectoryIssueCountRefresh();
    });
  connect(
    this,
    &AppController::enabledExcludedScopesChanged,
    this,
    [this]() {
      invalidatePendingScanStart(
        QStringLiteral("Enabled exclusions changed while the scan was being prepared."));
      m_excludedWorkRepairReadySessionId = 0;
      m_excludedWorkRepairReadyDigest.clear();
      m_directoryIssueRecoveryReadySessionId = 0;
      m_excludedWorkRepairError.clear();
      requestDirectoryIssueCountRefresh();
    });
  connect(
    this,
    &AppController::scopesChanged,
    this,
    [this]() {
      invalidatePendingScanStart(
        QStringLiteral("Scan locations changed while the scan was being prepared."));
      m_excludedWorkRepairReadySessionId = 0;
      m_excludedWorkRepairReadyDigest.clear();
      m_directoryIssueRecoveryReadySessionId = 0;
      m_excludedWorkRepairError.clear();
    });
  connect(
    this,
    &AppController::enabledScopesChanged,
    this,
    [this]() {
      invalidatePendingScanStart(
        QStringLiteral("Enabled scan locations changed while the scan was being prepared."));
      m_excludedWorkRepairReadySessionId = 0;
      m_excludedWorkRepairReadyDigest.clear();
      m_directoryIssueRecoveryReadySessionId = 0;
      m_excludedWorkRepairError.clear();
    });
  connect(this, &AppController::scopesChanged, this, &AppController::refreshCacheHealthPresentation);
  connect(this, &AppController::enabledScopesChanged, this, &AppController::refreshCacheHealthPresentation);
  connect(this, &AppController::scopesChanged, this, &AppController::requestCacheHealthSummary);
  connect(this, &AppController::enabledScopesChanged, this, &AppController::requestCacheHealthSummary);
  connect(this, &AppController::scopesChanged, this, &AppController::refreshScopeStorageInfo);
  connect(
    this,
    &AppController::scanningChanged,
    this,
    &AppController::databaseStorageChanged);
  connect(
    this,
    &AppController::databaseInitializingChanged,
    this,
    &AppController::databaseStorageChanged);
  connect(
    this,
    &AppController::scanIndexResetStateChanged,
    this,
    &AppController::databaseStorageChanged);
  connect(
    this,
    &AppController::trashOperationInProgressChanged,
    this,
    &AppController::databaseStorageChanged);
  connect(
    this,
    &AppController::trashRecoveryStateChanged,
    this,
    &AppController::databaseStorageChanged);
  connect(
    this,
    &AppController::backgroundCleanupInProgressChanged,
    this,
    &AppController::databaseStorageChanged);

  const auto updateStorageMetricsPolling = [this]() {
    scheduleDatabaseStorageMetricsRefresh(true);
    updateDatabaseStorageMetricsTimer();
  };
  connect(this, &AppController::scanningChanged, this, updateStorageMetricsPolling);
  connect(
    this,
    &AppController::backgroundCleanupInProgressChanged,
    this,
    [this, updateStorageMetricsPolling]() {
      if (m_backgroundCleanupActiveManualSlice)
      {
        updateStorageMetricsPolling();
      }
    });
  connect(this, &AppController::databaseStorageChanged, this, [this]() {
    updateDatabaseStorageMetricsTimer();
  });

  m_deferredScanReaderRetryTimer.setSingleShot(true);
  connect(
    &m_deferredScanReaderRetryTimer,
    &QTimer::timeout,
    this,
    &AppController::resumeDeferredScanStartAfterDatabaseReader);

  m_backgroundMaintenanceIdleTimer.setSingleShot(true);
  m_backgroundMaintenanceIdleTimer.setInterval(kBackgroundMaintenanceIdleDelayMs);
  connect(
    &m_backgroundMaintenanceIdleTimer,
    &QTimer::timeout,
    this,
    &AppController::startBackgroundMaintenance);

  m_backgroundCleanupProgressTimer.setSingleShot(true);
  m_backgroundCleanupProgressTimer.setInterval(80);
  connect(
    &m_backgroundCleanupProgressTimer,
    &QTimer::timeout,
    this,
    [this]() { flushBackgroundCleanupProgress(m_backgroundCleanupGeneration); });

  initializeDuplicateReconciliation();

  m_cacheHealthProgressWatchdog.setInterval(1000);
  m_cacheHealthProgressWatchdog.setSingleShot(false);
  connect(&m_cacheHealthProgressWatchdog, &QTimer::timeout, this, [this]() {
    if (!m_cacheHealthVerificationInProgress || !m_cacheHealthProgressClock.isValid())
    {
      return;
    }
    const qint64 ageMs = m_cacheHealthProgressClock.elapsed();
    if (ageMs >= 5000
        && (m_cacheHealthPhase == CacheHealthPhase::AuthorizingScope
            || m_cacheHealthPhase == CacheHealthPhase::OpeningDatabase
            || m_cacheHealthPhase == CacheHealthPhase::CheckingFiles))
    {
      updateCacheHealthPhase(
        CacheHealthPhase::WaitingForFilesystem,
        QStringLiteral(
          "No verifier progress for %1 seconds; waiting for an authorized database or filesystem operation.")
          .arg(ageMs / 1000));
    }
    emit cacheHealthChanged();
  });
}

void AppController::startApplicationServices()
{
  if (!recoverPendingDatabaseRelocationAtStartup())
  {
    if (m_scanStartRequestPending)
    {
      settlePendingScanStartAfterDatabaseFailure(
        m_databaseStorageError.isEmpty()
          ? QStringLiteral("Database storage recovery failed before scanning could start.")
          : QStringLiteral("Database storage recovery failed: %1").arg(m_databaseStorageError));
    }
    return;
  }
  if (m_databaseStorageCancelToken)
  {
    // Asynchronous recovery continues in onDatabaseStorageOperationFinished.
    return;
  }
  if (!m_databaseReady && !m_databaseInitializing)
  {
    startDatabaseInitialization();
  }
}

bool AppController::recoverPendingDatabaseRelocationAtStartup()
{
  const auto resolved = dedup::DatabaseStorageManifest::resolve();
  if (!resolved)
  {
    m_databaseStorageError =
      QStringLiteral("Database storage recovery requires attention: %1").arg(resolved.error());
    m_databaseStoragePhase = DatabaseStoragePhase::Idle;
    emit databaseStorageChanged();
    setStatus(m_databaseStorageError);
    return false;
  }
  const bool configuredAtCanonicalDefault =
    storagePathsEqual(resolved->databasePath, resolved->defaultDatabasePath)
    || storagePathsEqual(resolved->databasePath, resolved->roamingDatabasePath);
  m_defaultDatabasePath = resolved->defaultDatabasePath;
  if (
    !resolved->pendingRelocation.has_value() && !configuredAtCanonicalDefault
    && !QFileInfo::exists(resolved->databasePath))
  {
    m_databaseStorageError =
      QStringLiteral(
        "The configured custom database does not exist at '%1'. Reconnect the storage, choose "
        "another directory, explicitly return to the default location, or exit. No replacement "
        "database was created.")
        .arg(resolved->databasePath);
    m_databaseStoragePhase = DatabaseStoragePhase::Idle;
    emit databaseStorageChanged();
    setStatus(m_databaseStorageError);
    return false;
  }
  if (!resolved->pendingRelocation.has_value())
  {
    refreshDatabaseStorageMetrics();
    return true;
  }

  auto location = *resolved;
  const dedup::PendingDatabaseRelocation pending = *location.pendingRelocation;
  m_databaseStoragePhase = DatabaseStoragePhase::Preparing;
  m_databaseStorageStage = QStringLiteral("Recovering an interrupted database relocation...");
  m_databaseStorageCancellable = false;
  emit databaseStorageChanged();

  // Clean up only after the manifest's parent directory has been verified again. Copying-phase
  // records have no prepared-file identity yet, so take it from the temporary file right before
  // removing it by handle. If either check fails, leave the manifest and file for explicit
  // recovery.
  const auto removeUnpublishedTemporary = [](
    const dedup::DatabaseStorageLocation& current,
    const QString& operationId,
    QString* cleanupError) {
    const auto authorized = dedup::DatabaseStorageManifest::validateTemporaryCleanup(
      current, operationId);
    if (!authorized)
    {
      if (cleanupError != nullptr)
      {
        *cleanupError = authorized.error();
      }
      return false;
    }
    if (!current.pendingRelocation.has_value()
        || !QFileInfo::exists(current.pendingRelocation->temporaryDatabasePath))
    {
      return true;
    }
    std::optional<dedup::DatabaseStoragePhysicalIdentity> expected =
      current.pendingRelocation->preparedDatabaseIdentity;
    if (!expected.has_value())
    {
      auto captured = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
        current.pendingRelocation->temporaryDatabasePath, false);
      if (!captured)
      {
        if (cleanupError != nullptr)
        {
          *cleanupError = QStringLiteral(
                            "The unpublished temporary database identity could not be bound: %1")
                            .arg(captured.error());
        }
        return false;
      }
      expected = std::move(*captured);
    }
    return dedup::DatabaseRelocationService::removeDatabaseAndSidecars(
      current.pendingRelocation->temporaryDatabasePath, *expected, cleanupError);
  };

  const auto clearRolledBackOperation = [&]() -> bool {
    QString cleanupError;
    if (!dedup::DatabaseRelocationService::restoreCompatibilityGuard(pending, &cleanupError))
    {
      m_databaseStorageError = cleanupError;
      return false;
    }
    const bool removed = removeUnpublishedTemporary(location, pending.operationId, &cleanupError);
    if (!removed)
    {
      if (cleanupError.isEmpty())
      {
        cleanupError = QStringLiteral(
          "Cannot remove the owned interrupted temporary database without an identity proof.");
      }
      m_databaseStorageError =
        QStringLiteral(
          "Interrupted relocation temporary state was retained at '%1' because its physical "
          "identity could not be revalidated: %2")
          .arg(pending.temporaryDatabasePath, cleanupError);
      return false;
    }
    const auto cleared =
      dedup::DatabaseStorageManifest::clearPendingRelocation(location, pending.operationId);
    if (!cleared)
    {
      m_databaseStorageError = cleared.error();
      return false;
    }
    location = *cleared;
    QString rebindError;
    if (!m_database.rebindDatabasePath(location.databasePath, &rebindError))
    {
      m_databaseStorageError = rebindError;
      return false;
    }
    return true;
  };

  const auto recoveredAction = [&]() {
    if (!pending.intentRecorded)
    {
      // A pending record without an intent gives no permission to clean up the source. Treat it as
      // UseExisting so recovery never deletes it.
      return DatabaseStorageAction::UseExisting;
    }
    switch (pending.intent)
    {
      case dedup::DatabaseRelocationIntent::Migrate:
        return DatabaseStorageAction::Migrate;
      case dedup::DatabaseRelocationIntent::Fresh:
        return DatabaseStorageAction::Fresh;
      case dedup::DatabaseRelocationIntent::UseExisting:
        return DatabaseStorageAction::UseExisting;
    }
    return DatabaseStorageAction::UseExisting;
  };

  const auto recoveredPrepareMode = [&]() {
    if (pending.intentRecorded && pending.intent == dedup::DatabaseRelocationIntent::Fresh)
    {
      return dedup::DatabaseRelocationService::PrepareMode::FreshPreservingTrash;
    }
    return dedup::DatabaseRelocationService::PrepareMode::ExistingDatabaseSnapshot;
  };

  // Publishing and validating run the external helper for minutes on a large copy. They continue on
  // the storage watcher, with Preparing as the gate, and finish in
  // onDatabaseStorageOperationFinished.
  const auto activatePublishedDestination =
    [&](
      const std::optional<dedup::DatabaseRelocationHelperRequest>& publishRequest,
      const bool markPublished) {
      dedup::DatabaseRelocationHelperRequest validationRequest;
      validationRequest.operation = dedup::DatabaseRelocationHelperOperation::ValidateExisting;
      validationRequest.mode = recoveredPrepareMode();
      validationRequest.sourceDatabasePath = pending.sourceDatabasePath;
      validationRequest.destinationDatabasePath = pending.destinationDatabasePath;
      validationRequest.identityAuthorization.sourceDatabaseIdentity =
        pending.sourceDatabaseIdentity;
      validationRequest.identityAuthorization.sourceParentIdentity = pending.sourceParentIdentity;
      validationRequest.identityAuthorization.destinationParentIdentity =
        pending.destinationParentIdentity;
      validationRequest.identityAuthorization.destinationDatabaseIdentity =
        pending.publishedDatabaseIdentity.has_value()
          ? pending.publishedDatabaseIdentity
          : pending.preparedDatabaseIdentity;
      DatabaseStorageOperationResult operation;
      operation.startupRecovery = true;
      operation.action = recoveredAction();
      operation.operationId = pending.operationId;
      operation.sourceDatabasePath = pending.sourceDatabasePath;
      operation.destinationDatabasePath = pending.destinationDatabasePath;
      auto cancellation = std::make_shared<std::atomic_bool>(false);
      m_databaseStorageCancelToken = cancellation;
      dedup::DatabaseRelocationHelperClient::Options helperOptions;
      helperOptions.helperPath = m_databaseRelocationHelperPath;
      m_databaseStorageWatcher.setFuture(QtConcurrent::run(
        [operation,
         location,
         publishRequest,
         markPublished,
         validationRequest,
         cancellation,
         helperOptions]() mutable {
          const dedup::DatabaseRelocationHelperClient helper(helperOptions);
          if (publishRequest.has_value())
          {
            const auto published = helper.run(*publishRequest, cancellation.get());
            if (!published.success)
            {
              operation.errorMessage =
                QStringLiteral("Interrupted relocation publication could not resume: %1")
                  .arg(published.errorMessage);
              return operation;
            }
          }
          if (markPublished)
          {
            const auto markedPublished = dedup::DatabaseStorageManifest::markDestinationPublished(
              location, operation.operationId);
            if (!markedPublished)
            {
              operation.errorMessage = markedPublished.error();
              return operation;
            }
            location = *markedPublished;
          }
          const auto validation = helper.run(validationRequest, cancellation.get());
          if (!validation.success)
          {
            operation.errorMessage =
              QStringLiteral("The published relocation destination failed startup validation: %1")
                .arg(validation.errorMessage);
            return operation;
          }
          const auto activated =
            dedup::DatabaseStorageManifest::activateDestination(location, operation.operationId);
          if (!activated)
          {
            operation.errorMessage = activated.error();
            return operation;
          }
          operation.location = *activated;
          operation.destinationActivated = true;
          operation.success = true;
          return operation;
        }));
    };

  switch (pending.phase)
  {
    case dedup::DatabaseRelocationPhase::Copying:
      if (!clearRolledBackOperation())
      {
        break;
      }
      m_databaseStorageError =
        QStringLiteral("An interrupted uncommitted database copy was safely rolled back.");
      break;
    case dedup::DatabaseRelocationPhase::CopyReady:
    {
      const bool temporaryExists = QFileInfo::exists(pending.temporaryDatabasePath);
      const bool destinationExists = QFileInfo::exists(pending.destinationDatabasePath);
      if (temporaryExists && destinationExists && !pending.destinationGuardIdentity)
      {
        m_databaseStorageError = QStringLiteral(
          "Interrupted relocation recovery found both the validated temporary database '%1' and "
          "the destination '%2'. Neither copy was changed; choose which database to use.")
                                   .arg(
                                     pending.temporaryDatabasePath,
                                     pending.destinationDatabasePath);
        break;
      }
      if (!temporaryExists && !destinationExists)
      {
        m_databaseStorageError = QStringLiteral(
          "Interrupted relocation recovery could not find either the recorded temporary database "
          "'%1' or destination '%2'. The source remains authoritative.")
                                   .arg(
                                     pending.temporaryDatabasePath,
                                     pending.destinationDatabasePath);
        break;
      }

      std::optional<dedup::DatabaseRelocationHelperRequest> publishRequest;
      if (temporaryExists)
      {
        publishRequest.emplace();
        publishRequest->operation = dedup::DatabaseRelocationHelperOperation::Publish;
        publishRequest->mode = recoveredPrepareMode();
        publishRequest->sourceDatabasePath = pending.sourceDatabasePath;
        publishRequest->temporaryDatabasePath = pending.temporaryDatabasePath;
        publishRequest->destinationDatabasePath = pending.destinationDatabasePath;
        publishRequest->identityAuthorization.sourceDatabaseIdentity =
          pending.sourceDatabaseIdentity;
        publishRequest->identityAuthorization.sourceParentIdentity = pending.sourceParentIdentity;
        publishRequest->identityAuthorization.destinationParentIdentity =
          pending.destinationParentIdentity;
        publishRequest->identityAuthorization.temporaryDatabaseIdentity =
          pending.preparedDatabaseIdentity;
        publishRequest->identityAuthorization.destinationGuardIdentity = pending.destinationGuardIdentity;
      }
      else if (
        pending.intentRecorded
        && pending.intent != dedup::DatabaseRelocationIntent::UseExisting)
      {
        // The rename was done before the phase record was updated. The identity saved for the
        // prepared file tells whether this is the published one.
        const auto publishedIdentity =
          dedup::DatabaseStorageManifest::capturePhysicalIdentity(
            pending.destinationDatabasePath, false);
        if (
          !publishedIdentity || !pending.preparedDatabaseIdentity.has_value()
          || !publishedIdentity->sameObject(*pending.preparedDatabaseIdentity))
        {
          m_databaseStorageError =
            publishedIdentity
              ? QStringLiteral(
                  "The destination at '%1' is not the physically validated relocation copy. "
                  "The source remains authoritative.")
                  .arg(pending.destinationDatabasePath)
              : QStringLiteral("Cannot revalidate the interrupted destination '%1': %2")
                  .arg(pending.destinationDatabasePath, publishedIdentity.error());
          break;
        }
      }

      activatePublishedDestination(publishRequest, true);
      return true;
    }
    case dedup::DatabaseRelocationPhase::DestinationPublished:
      activatePublishedDestination(std::nullopt, false);
      return true;
    case dedup::DatabaseRelocationPhase::DestinationActivated:
    {
      QString rebindError;
      if (!m_database.rebindDatabasePath(location.databasePath, &rebindError))
      {
        m_databaseStorageError = rebindError;
        break;
      }
      DatabaseStorageOperationResult operation;
      operation.success = true;
      operation.destinationActivated = true;
      operation.action = recoveredAction();
      operation.operationId = pending.operationId;
      operation.sourceDatabasePath = pending.sourceDatabasePath;
      operation.destinationDatabasePath = pending.destinationDatabasePath;
      operation.location = location;
      m_pendingDatabaseStorageActivation = std::move(operation);
      break;
    }
    case dedup::DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure:
      if (!clearRolledBackOperation())
      {
        break;
      }
      m_databaseStorageError =
        QStringLiteral("The original database was restored after an interrupted activation.");
      break;
  }

  if (!m_databaseStorageError.isEmpty() && !m_pendingDatabaseStorageActivation.has_value())
  {
    const bool safeInformationalRollback =
      m_databaseStorageError.startsWith(QStringLiteral("An interrupted uncommitted"))
      || m_databaseStorageError.startsWith(QStringLiteral("The original database was restored"));
    m_databaseStoragePhase = DatabaseStoragePhase::Idle;
    m_databaseStorageStage.clear();
    emit databaseStorageChanged();
    if (!safeInformationalRollback)
    {
      setStatus(m_databaseStorageError);
      return false;
    }
  }
  refreshDatabaseStorageMetrics();
  return true;
}

AppController::~AppController()
{
  m_shuttingDown = true;
  ++m_scopeStorageProbeGeneration;
  m_resourceGovernor->close();
  m_scanProgressMailbox->close();
  m_asyncCallbackGate->closed.store(true, std::memory_order_release);
  m_pendingBackgroundMaintenance = false;
  m_scanStartPendingAfterCleanup = false;
  m_restorePersistedResultsAfterIncompleteScan = false;
  m_pendingSelectedFilesLoad = SelectedFilesLoadRequest();
  m_pendingDuplicateGroupsLoad = DuplicateGroupsLoadRequest();
  m_pendingExcludedScopePruneScopes.clear();
  cancelDuplicateReconciliation();
  m_backgroundMaintenanceIdleTimer.stop();
  m_backgroundCleanupProgressTimer.stop();
  m_databaseStorageMetricsTimer.stop();
  m_databaseStorageMetricsStaleTimer.stop();

  ShutdownCoordinator::cancel(
    m_scanControl,
    {m_duplicateReconciliationCancelToken,
     m_backgroundCleanupCancelToken,
     m_trashMoveCancelToken,
     m_trashRecoveryCancelToken,
     m_databaseInitCancelToken,
     m_databaseStorageCancelToken,
     m_storageMaintenanceCancelToken,
     m_storageDiagnosticsCancelToken,
     m_selectedFilesLoadCancelToken,
     m_selectedLocationIndexCancelToken,
     m_selectedLocationPageCancelToken,
     m_duplicateGroupsLoadCancelToken,
     m_partialResultsRefreshCancelToken,
     m_excludedScopePruneCancelToken,
     m_bulkMarkCancelToken,
     m_excludedWorkRepairCancelToken,
     m_cacheHealthSummaryCancelToken,
     m_sourceVolumeHealthCancelToken,
     m_directoryIssuesLoadCancelToken,
     m_directoryIssueCountCancelToken,
     m_directoryIssueExclusionPreviewCancelToken,
     m_directoryIssueClearCancelToken,
     m_directoryIssueRetryCancelToken});
  if (m_databaseCandidateCancelToken)
  {
    m_databaseCandidateCancelToken->store(true, std::memory_order_release);
  }
  if (m_databaseInitControl != nullptr)
  {
    m_databaseInitControl->requestShutdown();
  }
  m_workScheduler->cancelPending();

  if (m_databaseInitWatcher.isRunning())
  {
    m_databaseInitWatcher.waitForFinished();
  }
  if (m_scanIndexResetWatcher.isRunning())
  {
    m_scanIndexResetWatcher.waitForFinished();
  }
  if (m_databaseCandidateWatcher.isRunning())
  {
    m_databaseCandidateWatcher.waitForFinished();
  }
  if (m_databaseStorageWatcher.isRunning())
  {
    m_databaseStorageWatcher.waitForFinished();
  }
  if (m_databaseStorageMetricsWatcher.isRunning())
  {
    m_databaseStorageMetricsWatcher.waitForFinished();
  }
  if (m_storageDiagnosticsWatcher.isRunning())
  {
    m_storageDiagnosticsWatcher.waitForFinished();
  }
  if (m_storageMaintenanceWatcher.isRunning())
  {
    m_storageMaintenanceWatcher.waitForFinished();
  }
  if (m_sourceVolumeHealthWatcher.isRunning())
  {
    m_sourceVolumeHealthWatcher.waitForFinished();
  }
  QFuture<DatabaseInitResult> databaseInitFuture = m_databaseInitWatcher.future();
  if (databaseInitFuture.isValid() && databaseInitFuture.resultCount() > 0)
  {
    DatabaseInitResult databaseInitResult = databaseInitFuture.takeResult();
    if (
      databaseInitResult.writeCoordinator != nullptr
      && databaseInitResult.writeCoordinator != m_dbWriteCoordinator)
    {
      ShutdownCoordinator::stopWriter(&databaseInitResult.writeCoordinator);
    }
  }
  if (m_scanWatcher.isRunning())
  {
    m_scanWatcher.waitForFinished();
  }
  if (m_databaseInitControl != nullptr)
  {
    m_databaseInitControl->clearWriter();
    m_databaseInitControl.reset();
  }
  if (m_directoryIssueClearWatcher.isRunning())
  {
    m_directoryIssueClearWatcher.waitForFinished();
  }
  if (m_directoryIssueRetryWatcher.isRunning())
  {
    m_directoryIssueRetryWatcher.waitForFinished();
  }
  if (m_excludedWorkRepairWatcher.isRunning())
  {
    m_excludedWorkRepairWatcher.waitForFinished();
  }
  // Stop the writer before waiting for any other watcher. A cancelled scan may have queued its
  // final partial save just before finishing, and watchers waiting behind it would deadlock
  // shutdown. The coordinator still finishes accepted work before it closes SQLite.
  if (m_dbWriteCoordinator != nullptr)
  {
    m_dbWriteCoordinator->requestStop();
  }
  m_workScheduler->close();
  if (m_trashMoveWatcher.isRunning())
  {
    m_trashMoveWatcher.waitForFinished();
  }
  if (m_trashRecoveryWatcher.isRunning())
  {
    m_trashRecoveryWatcher.waitForFinished();
  }
  m_duplicateReconciliationWatcher.waitForFinished();
  if (m_backgroundCleanupWatcher.isRunning())
  {
    m_backgroundCleanupWatcher.waitForFinished();
  }
  if (m_manualCacheVerificationRunWatcher.isRunning())
  {
    m_manualCacheVerificationRunWatcher.waitForFinished();
  }
  if (m_cacheHealthSummaryWatcher.isRunning())
  {
    m_cacheHealthSummaryWatcher.waitForFinished();
  }
  if (m_selectedFilesLoadWatcher.isRunning())
  {
    m_selectedFilesLoadWatcher.waitForFinished();
  }
  if (m_selectedLocationIndexWatcher.isRunning())
  {
    m_selectedLocationIndexWatcher.waitForFinished();
  }
  const QFuture<SelectedLocationIndexResult> locationIndexFuture =
    m_selectedLocationIndexWatcher.future();
  if (locationIndexFuture.isValid() && locationIndexFuture.resultCount() > 0)
  {
    DuplicateQueryService::removeLocationManifest(
      locationIndexFuture.result().index.manifestPath);
  }
  if (m_selectedLocationPageWatcher.isRunning() || m_selectedLocationPageCompletionPending)
  {
    m_selectedLocationPageWatcher.waitForFinished();
  }
  if (m_duplicateGroupsLoadWatcher.isRunning())
  {
    m_duplicateGroupsLoadWatcher.waitForFinished();
  }
  if (m_partialResultsRefreshWatcher.isRunning())
  {
    m_partialResultsRefreshWatcher.waitForFinished();
  }
  m_shellOpenThreadPool.clear();
  if (m_excludedScopePruneWatcher.isRunning())
  {
    m_excludedScopePruneWatcher.waitForFinished();
  }
  if (m_bulkMarkWatcher.isRunning())
  {
    m_bulkMarkWatcher.waitForFinished();
  }
  if (m_directoryIssuesLoadWatcher.isRunning())
  {
    m_directoryIssuesLoadWatcher.waitForFinished();
  }
  if (m_directoryIssueCountWatcher.isRunning())
  {
    m_directoryIssueCountWatcher.waitForFinished();
  }
  if (m_directoryIssueExclusionPreviewWatcher.isRunning())
  {
    m_directoryIssueExclusionPreviewWatcher.waitForFinished();
  }
  ShutdownCoordinator::stopWriter(&m_dbWriteCoordinator);
  // The current summary stays on disk; the next launch may adopt it.
  for (const QString& path : std::as_const(m_retiredGroupsSummaryPaths))
    DuplicateQueryService::removeGroupsSummary(path);
  DuplicateQueryService::removeLocationManifest(m_selectedLocationManifestPath);
  for (const QString& path : std::as_const(m_pendingLocationManifestRemovals))
  {
    DuplicateQueryService::removeLocationManifest(path);
  }
}

void AppController::startDatabaseInitialization()
{
  if (m_databaseReady || m_databaseInitializing)
  {
    return;
  }

  const bool hadStorageDiagnostics = !m_storageDiagnosticsPath.isEmpty()
    || m_storageDiagnostics.available || m_storageDiagnosticsRefreshPending;
  if (hadStorageDiagnostics
      && (normalizePathForCompare(m_storageDiagnosticsPath)
            != normalizePathForCompare(m_database.databasePath())
          || m_storageDiagnosticsDataEpoch != m_dataEpoch))
  {
    invalidateStorageDiagnosticsForDatabaseTransition();
    m_storageDiagnosticsRefreshPending = true;
  }

  m_databaseInitializing = true;
  m_cacheOpenFailed = false;
  emit databaseInitializingChanged();
  setStatus(QStringLiteral("Loading saved scan data..."));

  auto cancelToken = std::make_shared<std::atomic_bool>(false);
  auto initControl = std::make_shared<DatabaseInitControl>();
  m_databaseInitCancelToken = cancelToken;
  m_databaseInitControl = initControl;
  const ScopeAuthorizationResolver scopeAuthorizationResolver = m_scopeAuthorizationResolver;
  const TrashCapabilityResolver trashCapabilityResolver = m_trashCapabilityResolver;
  // The UI thread picks and recovers the storage location before initialization. Give the worker
  // that same path so nothing can resolve a different manifest/database pair during startup.
  const QString immutableDatabasePath = m_database.databasePath();
  const QString immutableProfileStatePath = m_profileStatePath;
  const QString initializationOperationId =
    dedup::diagnostics::createOperationId(QStringLiteral("database-init"));
  QPointer<AppController> controller(this);
  const std::shared_ptr<AsyncCallbackGate> callbackGate = m_asyncCallbackGate;
  const int startupExcludedWorkRepairBatchSize = m_startupExcludedWorkRepairBatchSizeForTesting;
  const auto publishStartupStatus = [controller, callbackGate, cancelToken](const QString& status) {
    if (cancelToken->load(std::memory_order_acquire)
        || callbackGate->closed.load(std::memory_order_acquire))
    {
      return;
    }
    QCoreApplication* app = QCoreApplication::instance();
    if (app == nullptr)
    {
      return;
    }
    QMetaObject::invokeMethod(
      app,
      [controller, callbackGate, cancelToken, status]() {
        if (controller && controller->m_databaseInitializing && !controller->m_shuttingDown
            && !cancelToken->load(std::memory_order_acquire)
            && !callbackGate->closed.load(std::memory_order_acquire))
        {
          controller->setStatus(status);
        }
      },
      Qt::QueuedConnection);
  };
  QFuture<DatabaseInitResult> future = QtConcurrent::run(
    [cancelToken,
     initControl,
     scopeAuthorizationResolver,
     trashCapabilityResolver,
     immutableDatabasePath,
     immutableProfileStatePath,
     initializationOperationId,
     startupExcludedWorkRepairBatchSize,
     publishStartupStatus]()
      -> DatabaseInitResult {
      DatabaseInitResult initResult;
      auto cancelResult = [&]() {
        if (initResult.writeCoordinator != nullptr)
        {
          static_cast<void>(initResult.writeCoordinator->stopAndJoin());
          initResult.writeCoordinator.reset();
        }
        initControl->clearWriter();
        initResult.cancelled = true;
        return std::move(initResult);
      };
      const auto cancellationRequested = [&]() {
        return cancelToken->load(std::memory_order_acquire) || initControl->shutdownWasRequested();
      };
      if (cancellationRequested())
      {
        return cancelResult();
      }

      DatabaseManager bootstrapDatabase(immutableDatabasePath);
      QString initError;
      DatabaseInitializationStageTimer bootstrapStage(
        initializationOperationId,
        QStringLiteral("bootstrap_database"),
        cancellationRequested);
      if (!bootstrapDatabase.initialize(
            &initError, DatabaseManager::InitializeMode::Full, cancelToken.get()))
      {
        if (cancellationRequested())
        {
          bootstrapStage.cancel(initError);
          return cancelResult();
        }
        bootstrapStage.fail(initError);
        initResult.initErrorMessage = initError;
        initResult.cacheOpenFailed = true;
        return initResult;
      }
      bootstrapStage.complete();
      initResult.schemaUpgradeInfo = bootstrapDatabase.schemaUpgradeInfo();
      if (cancellationRequested())
      {
        return cancelResult();
      }

      // The profile lives in Local AppData and stays there when the cache is reset or moved. A new
      // profile is saved as Uninitialized until startup initializes it, so a crash here isn't
      // mistaken for a configured profile.
      dedup::ProfileStateStore profileState(immutableProfileStatePath);
      QString profileError;
      if (!profileState.open(&profileError))
      {
        initResult.profileStateHealth = profileState.health();
        initResult.profileStateHealth.errorMessage = profileError;
        initResult.initErrorMessage =
          profileError.isEmpty()
            ? QStringLiteral("The profile configuration database could not be opened.")
            : profileError;
        return initResult;
      }
      auto provenance = profileState.loadProvenance();
      if (!provenance)
      {
        initResult.profileStateHealth = profileState.health();
        initResult.profileStateHealth.errorMessage = provenance.error();
        initResult.initErrorMessage = provenance.error();
        return initResult;
      }
      if (provenance->state == dedup::ProfileInitializationState::Uninitialized)
      {
        // The cache holds no profile settings, so an uninitialized profile starts empty. Cache rows
        // are left alone. The user has to add scopes before the next scan.
        if (!profileState.initializeEmptyProfile(&profileError))
        {
          initResult.profileStateHealth = profileState.health();
          initResult.profileStateHealth.errorMessage = profileError;
          initResult.initErrorMessage =
            profileError.isEmpty()
              ? QStringLiteral("An empty profile could not be initialized.")
              : profileError;
          return initResult;
        }
        // A cache from before this startup has lost its profile, so tell the user why the
        // configured locations are gone. A cache created by this startup is a normal first launch.
        if (initResult.schemaUpgradeInfo.sourceSchemaVersion != 0)
        {
          initResult.profileRecoveryWarning = QStringLiteral(
            "The scan cache is detached from its profile configuration. A new empty profile was "
            "initialized safely; add scan locations before starting a scan.");
        }
      }
      auto profileSnapshot = profileState.loadSnapshot();
      if (!profileSnapshot)
      {
        initResult.profileStateHealth = profileState.health();
        initResult.profileStateHealth.errorMessage = profileSnapshot.error();
        initResult.initErrorMessage = profileSnapshot.error();
        return initResult;
      }
      initResult.profileStateHealth = profileState.health();
      initResult.profileStateRevision = profileSnapshot->revision;
      initResult.profileConfigurationDigest = profileSnapshot->configurationDigest;
      QHash<QString, bool> excludedEnabled;
      excludedEnabled.reserve(profileSnapshot->excludedScopes.size());
      for (const dedup::ProfileScopeRecord& record : profileSnapshot->includedScopes)
      {
        initResult.scopes.push_back(record.path);
        if (record.enabled)
        {
          initResult.enabledScopes.push_back(record.path);
        }
      }
      for (const dedup::ProfileScopeRecord& record : profileSnapshot->excludedScopes)
      {
        initResult.excludedScopes.push_back(record.path);
        excludedEnabled.insert(dedup::normalizePathForCompare(record.path), record.enabled);
        if (record.enabled)
        {
          initResult.enabledExcludedScopes.push_back(record.path);
        }
      }
      initResult.scopeLocatorExclusions.reserve(profileSnapshot->locatorExclusions.size());
      for (const dedup::ProfileLocatorExclusionRecord& record :
           profileSnapshot->locatorExclusions)
      {
        initResult.scopeLocatorExclusions.push_back(DatabaseManager::ScopeLocatorExclusion{
          .path = record.path,
          .anchorScope = record.anchorScope,
          .sourceIssueId = record.sourceIssueId,
          .createdMs = record.createdMs,
          .enabled = excludedEnabled.value(dedup::normalizePathForCompare(record.path), false),
        });
      }
      if (cancellationRequested())
      {
        return cancelResult();
      }

      DatabaseInitializationStageTimer writerStage(
        initializationOperationId,
        QStringLiteral("writer_initialize"),
        cancellationRequested);
      initResult.writeCoordinator = std::make_shared<DbWriteCoordinator>(
        bootstrapDatabase.databasePath(), initControl->writerStartupStopToken());
      initControl->publishWriter(initResult.writeCoordinator);
      if (cancellationRequested())
      {
        writerStage.cancel();
        return cancelResult();
      }
      if (!initResult.writeCoordinator->ready())
      {
        initResult.initErrorMessage = initResult.writeCoordinator->initializationError();
        writerStage.fail(initResult.initErrorMessage);
        initResult.writeCoordinator.reset();
        initControl->clearWriter();
        return initResult;
      }
      writerStage.complete();

      if (!initResult.schemaUpgradeInfo.resetRequired)
      {
        DatabaseInitializationStageTimer partialRecoveryStage(
          initializationOperationId,
          QStringLiteral("partial_scan_recovery"),
          cancellationRequested);
        const PartialScanPersistenceResult partialRecovery =
          ScanWorker::recoverInterruptedPartialResults(
            initResult.writeCoordinator, initControl->writerStartupStopToken());
        if (cancellationRequested())
        {
          partialRecoveryStage.cancel(partialRecovery.errorMessage);
          return cancelResult();
        }
        initResult.recoveredPartialRows = partialRecovery.persistedRows;
        initResult.partialScanRecoveryWarning = partialRecovery.errorMessage;
        if (!partialRecovery.errorMessage.isEmpty())
        {
          partialRecoveryStage.fail(partialRecovery.errorMessage);
        }
        else
        {
          partialRecoveryStage.complete();
        }

        DatabaseInitializationStageTimer durableRecoveryStage(
          initializationOperationId,
          QStringLiteral("durable_scan_recovery"),
          cancellationRequested);
        try
        {
          const auto durableRecovery =
            initResult.writeCoordinator
              ->submitCancellable(
                [](QSqlDatabase& writeDatabase) {
                  QString error;
                  const bool recovered =
                    dedup::DurableScanState::recoverInterruptedWork(writeDatabase, &error);
                  return std::pair{recovered, error};
                },
                initControl->writerStartupStopToken(),
                DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
              .get();
          initResult.durableScanRecoveryHealthy = durableRecovery.first;
          if (!durableRecovery.first)
          {
            initResult.partialScanRecoveryWarning =
              initResult.partialScanRecoveryWarning.isEmpty()
                ? durableRecovery.second
                : QStringLiteral("%1 %2")
                    .arg(initResult.partialScanRecoveryWarning, durableRecovery.second);
          }
        }
        catch (const DbWriteCoordinator::Cancelled&)
        {
          durableRecoveryStage.cancel(QStringLiteral("Database writer cancelled recovery."));
          return cancelResult();
        }
        catch (const std::exception& error)
        {
          initResult.durableScanRecoveryHealthy = false;
          const QString durableError = QString::fromUtf8(error.what());
          initResult.partialScanRecoveryWarning =
            initResult.partialScanRecoveryWarning.isEmpty()
                  ? durableError
                  : QStringLiteral("%1 %2")
                      .arg(initResult.partialScanRecoveryWarning, durableError);
          durableRecoveryStage.fail(durableError);
        }
        if (durableRecoveryStage.isActive())
        {
          if (initResult.durableScanRecoveryHealthy)
          {
            durableRecoveryStage.complete();
          }
          else
          {
            durableRecoveryStage.fail(initResult.partialScanRecoveryWarning);
          }
        }
      }

      // Recycle-journal recovery doesn't need the cache rows. The journal stores and checks its own
      // path keys and file identities.
      DatabaseInitializationStageTimer trashRecoveryStage(
        initializationOperationId,
        QStringLiteral("trash_recovery"),
        cancellationRequested);
      const TrashService::RecoveryResult recovery = TrashService::recoverIncompleteOperations(
        bootstrapDatabase.databasePath(),
        cancelToken.get(),
        initResult.writeCoordinator,
        trashCapabilityResolver);
      if (recovery.cancelled || cancellationRequested())
      {
        trashRecoveryStage.cancel(recovery.errorMessage);
        return cancelResult();
      }
      initResult.trashRecoveryHealthy = recovery.success;
      initResult.unresolvedTrashHistoryCount = recovery.failedItems;
      if (!recovery.success)
      {
        initResult.trashRecoveryWarning = recovery.errorMessage;
        trashRecoveryStage.fail(recovery.errorMessage);
      }
      else
      {
        trashRecoveryStage.complete();
      }
      if (cancellationRequested())
      {
        return cancelResult();
      }
      QStringList enabledLocatorOnlyExcludedScopes;
      enabledLocatorOnlyExcludedScopes.reserve(initResult.scopeLocatorExclusions.size());
      for (const DatabaseManager::ScopeLocatorExclusion& exclusion :
           std::as_const(initResult.scopeLocatorExclusions))
      {
        if (
          exclusion.enabled
          && initResult.enabledExcludedScopes.contains(exclusion.path, Qt::CaseSensitive))
        {
          enabledLocatorOnlyExcludedScopes.push_back(exclusion.path);
        }
      }
      // The executable's own folder is excluded as a path rule. Keep it in the saved configuration
      // so discovery and journal replay skip it, but never pass it to ScopeAuthorization, which
      // rejects protected roots given as user scopes.
      appendApplicationDirectoryProtection(
        initResult.enabledScopes, &enabledLocatorOnlyExcludedScopes);
      QVector<dedup::PersistedScope> persistedScopes;
      persistedScopes.reserve(
        initResult.enabledScopes.size() + initResult.enabledExcludedScopes.size());
      for (const QString& scope : std::as_const(initResult.enabledScopes))
      {
        persistedScopes.push_back(
          dedup::PersistedScope{dedup::PersistedScopeKind::Included, scope});
      }
      for (const QString& scope : std::as_const(initResult.enabledExcludedScopes))
      {
        if (enabledLocatorOnlyExcludedScopes.contains(scope, Qt::CaseSensitive))
        {
          continue;
        }
        persistedScopes.push_back(
          dedup::PersistedScope{dedup::PersistedScopeKind::Excluded, scope});
      }
      DatabaseInitializationStageTimer scopeAuthorizationStage(
        initializationOperationId,
        QStringLiteral("scope_authorization"),
        cancellationRequested);
      dedup::ScopeAuthorizationResult scopeAuthorization;
      if (scopeAuthorizationResolver)
      {
        scopeAuthorization = scopeAuthorizationResolver(persistedScopes, 0);
      }
      else
      {
        dedup::ScopeAuthorizationOptions authorizationOptions;
        authorizationOptions.stopToken = initControl->writerStartupStopToken();
        authorizationOptions.cancellationToken = cancelToken;
        scopeAuthorization =
          dedup::authorizePersistedScopes(std::move(authorizationOptions), persistedScopes, 0);
      }
      if (cancellationRequested())
      {
        scopeAuthorizationStage.cancel();
        return cancelResult();
      }
      if (scopeAuthorization.completion == dedup::ScopeAuthorizationCompletion::Cancelled)
      {
        scopeAuthorizationStage.cancel(
          QStringLiteral("Scope authorization cancellation was requested."));
        return cancelResult();
      }
      if (scopeAuthorization.completion != dedup::ScopeAuthorizationCompletion::Completed)
      {
        scopeAuthorizationStage.fail(
          QStringLiteral("Scope authorization did not complete within its bounded safety window."));
        initResult.scopeAuthorizationHealthy = false;
        initResult.quarantinedScopeMessages.push_back(
          QStringLiteral("Scope authorization did not complete within its bounded safety window."));
      }
      else if (!scopeAuthorization.allAuthorized())
      {
        // An injected resolver may return Completed without a usable snapshot. Treat any incomplete
        // result as failed, even without quarantine diagnostics.
        initResult.scopeAuthorizationHealthy = false;
        if (scopeAuthorization.quarantinedScopes.isEmpty())
        {
          scopeAuthorizationStage.fail(
            QStringLiteral("Scope authorization returned no usable authority snapshot."));
          initResult.quarantinedScopeMessages.push_back(
            QStringLiteral("Scope authorization returned no usable authority snapshot."));
        }
      }
      for (const dedup::QuarantinedScope& quarantined : scopeAuthorization.quarantinedScopes)
      {
        if (!quarantined.locator.isEmpty()
            && !initResult.quarantinedScopes.contains(quarantined.locator, Qt::CaseSensitive))
        {
          initResult.quarantinedScopes.push_back(quarantined.locator);
        }
        initResult.quarantinedScopeMessages.push_back(QStringLiteral("%1: %2").arg(
          dedup::scopeQuarantineReasonName(quarantined.reason), quarantined.detail));
        qCWarning(dedup::diagnostics::startup).noquote()
          << QStringLiteral("Persisted %1 scope quarantined (%2): %3")
               .arg(
                 quarantined.kind == dedup::PersistedScopeKind::Excluded
                   ? QStringLiteral("excluded")
                   : QStringLiteral("included"),
                 dedup::scopeQuarantineReasonName(quarantined.reason),
                 dedup::diagnostics::pathForLog(quarantined.locator));
        initResult.scopeAuthorizationHealthy = false;
      }
      std::sort(
        initResult.quarantinedScopes.begin(),
        initResult.quarantinedScopes.end(),
        [](const QString& lhs, const QString& rhs) {
          return lhs.compare(rhs, Qt::CaseSensitive) < 0;
        });
      if (scopeAuthorizationStage.isActive())
      {
        if (initResult.scopeAuthorizationHealthy)
        {
          scopeAuthorizationStage.complete();
        }
        else
        {
          scopeAuthorizationStage.fail(
            QStringLiteral("One or more persisted scopes were quarantined."));
        }
      }
      initResult.hasCompletedScanRuns = bootstrapDatabase.hasCompletedScanRuns();
      initResult.resultsLineage = bootstrapDatabase.resultsLineage();
      initResult.hasPartialResults = bootstrapDatabase.hasPartialResults();
      if (!initResult.schemaUpgradeInfo.resetRequired)
      {
        QString durableConfigurationError;
        QStringList scanExcludedScopes = initResult.enabledExcludedScopes;
        appendApplicationDirectoryProtection(initResult.enabledScopes, &scanExcludedScopes);
        const auto desiredConfiguration = discoveryConfigurationForAuthorization(
          scopeAuthorization,
          scanExcludedScopes,
          dedup::MediaMode::Both,
          0);
        if (desiredConfiguration.has_value())
        {
          initResult.durableConfigurationStatus =
            classifyApplicationScanConfiguration(
              bootstrapDatabase, *desiredConfiguration, &durableConfigurationError);
        }
        else
        {
          dedup::DiscoveryConfigurationStatus status;
          status.session =
            bootstrapDatabase.latestDurableScanSession(&durableConfigurationError);
          status.compatibility =
            status.session.has_value()
              ? dedup::DiscoveryConfigurationCompatibility::RestartAffected
              : dedup::DiscoveryConfigurationCompatibility::NoSession;
          initResult.durableConfigurationStatus = std::move(status);
        }
        if (!durableConfigurationError.isEmpty())
        {
          initResult.partialScanRecoveryWarning =
            initResult.partialScanRecoveryWarning.isEmpty()
              ? durableConfigurationError
              : QStringLiteral("%1 %2")
                  .arg(initResult.partialScanRecoveryWarning, durableConfigurationError);
        }
        if (
          initResult.durableConfigurationStatus.has_value()
          && initResult.durableConfigurationStatus->session.has_value()
          && initResult.durableConfigurationStatus->session->state
               != dedup::DiscoverySessionState::Failed)
        {
          constexpr int kExcludedWorkRepairBatchSize = 4096;
          constexpr qint64 kStartupRepairStatusThrottleMs = 200;
          const int repairBatchSize = startupExcludedWorkRepairBatchSize > 0
                                        ? startupExcludedWorkRepairBatchSize
                                        : kExcludedWorkRepairBatchSize;
          initResult.excludedWorkRepairSessionId =
            initResult.durableConfigurationStatus->session->id;
          DatabaseInitializationStageTimer excludedRepairStage(
            initializationOperationId,
            QStringLiteral("excluded_work_repair"),
            cancellationRequested);
          bool publishedRepairProgress = false;
          try
          {
            bool moreRemaining = false;
            QElapsedTimer statusThrottle;
            do
            {
              const auto repair =
                initResult.writeCoordinator
                  ->submitCancellable(
                    [sessionId = initResult.excludedWorkRepairSessionId,
                     repairBatchSize](
                      QSqlDatabase& writeDatabase) {
                      QString error;
                      const auto repaired = dedup::DurableScanState::repairExcludedWork(
                        writeDatabase, sessionId, repairBatchSize, &error);
                      return std::pair{repaired, error};
                    },
                    initControl->writerStartupStopToken(),
                    DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
                  .get();
              if (!repair.first.has_value())
              {
                initResult.excludedWorkRepairError =
                  repair.second.isEmpty()
                    ? QStringLiteral("Excluded scan work could not be repaired safely.")
                    : repair.second;
                break;
              }
              initResult.excludedWorkRowsRetired += repair.first->rowsRetired;
              moreRemaining = repair.first->moreRemaining;
              if (moreRemaining && !cancellationRequested()
                  && (!publishedRepairProgress
                      || statusThrottle.elapsed() >= kStartupRepairStatusThrottleMs))
              {
                publishedRepairProgress = true;
                statusThrottle.restart();
                publishStartupStatus(
                  initResult.excludedWorkRowsRetired > 0
                    ? QStringLiteral("Cleaning up excluded scan data (%1 removed)...")
                        .arg(QLocale::system().toString(initResult.excludedWorkRowsRetired))
                    : QStringLiteral("Cleaning up excluded scan data..."));
              }
            } while (moreRemaining && !cancellationRequested());
            initResult.excludedWorkMoreRemaining = moreRemaining;
          }
          catch (const DbWriteCoordinator::Cancelled&)
          {
            excludedRepairStage.cancel(QStringLiteral("Excluded-work repair was cancelled."));
            return cancelResult();
          }
          catch (const std::exception& error)
          {
            initResult.excludedWorkRepairError = QString::fromUtf8(error.what());
          }
          // End the SQL stage before probing directories below, or a slow or offline probe is
          // counted as excluded-work SQL in the startup diagnostics.
          if (cancellationRequested())
          {
            excludedRepairStage.cancel();
            return cancelResult();
          }
          if (!initResult.excludedWorkRepairError.isEmpty())
          {
            excludedRepairStage.fail(initResult.excludedWorkRepairError);
          }
          else
          {
            excludedRepairStage.complete();
          }
          if (publishedRepairProgress)
          {
            publishStartupStatus(QStringLiteral("Loading saved scan data..."));
          }
          // Probe archived directory issues again now that the session is known, within a short
          // startup budget. Probes run on this thread, never on the writer. They don't follow links
          // and start from scope roots with a matching identity. Folders that are gone are dropped
          // with their cached files, replaced ones are dropped and requeued, reachable ones are
          // requeued, and anything unproven stays active.
          if (initResult.excludedWorkRepairError.isEmpty())
          {
            DatabaseInitializationStageTimer safeReopenStage(
              initializationOperationId,
              QStringLiteral("safe_reopen_recovery"),
              cancellationRequested);
            try
            {
              const qint64 recoverySessionId =
                initResult.durableConfigurationStatus->session->id;
              dedup::DirectoryIssueRecoveryPass pass;
              QString recoveryError;
              const auto recovered = dedup::DurableScanState::recoverDirectoryIssues(
                directoryIssueWriterRunner(
                  initResult.writeCoordinator, initControl->writerStartupStopToken()),
                recoverySessionId,
                pass,
                {},
                dedup::DirectoryIssueRecoveryBudget{
                  .batchRows = 64, .maximumElapsedMs = kStartupDirectoryIssueRecoveryBudgetMs},
                cancellationRequested,
                &recoveryError);
              if (!recovered.has_value())
              {
                safeReopenStage.fail(recoveryError);
                initResult.partialScanRecoveryWarning =
                  initResult.partialScanRecoveryWarning.isEmpty()
                    ? recoveryError
                    : QStringLiteral("%1 %2")
                        .arg(initResult.partialScanRecoveryWarning, recoveryError);
              }
              else
              {
                initResult.directoryIssueRecovery = *recovered;
                logDirectoryIssueRecovery(QStringLiteral("startup"), *recovered);
              }
            }
            catch (const DbWriteCoordinator::Cancelled&)
            {
              safeReopenStage.cancel(
                QStringLiteral("Safe-reopen recovery was cancelled."));
              return cancelResult();
            }
            catch (const std::exception& error)
            {
              const QString recoveryError = QString::fromUtf8(error.what());
              safeReopenStage.fail(recoveryError);
              initResult.partialScanRecoveryWarning =
                initResult.partialScanRecoveryWarning.isEmpty()
                  ? recoveryError
                  : QStringLiteral("%1 %2")
                      .arg(initResult.partialScanRecoveryWarning, recoveryError);
            }
            if (cancellationRequested())
            {
              safeReopenStage.cancel();
            }
            else
            {
              safeReopenStage.complete();
            }
          }
        }
      }
      if (cancellationRequested())
      {
        return cancelResult();
      }
      initResult.success = true;
      return initResult;
    });

  m_databaseInitWatcher.setFuture(future);
}

bool AppController::recoverSourceAfterActivationFailure(const QString& activationError)
{
  if (!m_pendingDatabaseStorageActivation.has_value())
  {
    return false;
  }

  const DatabaseStorageOperationResult operation = *m_pendingDatabaseStorageActivation;
  const auto rollback = dedup::DatabaseStorageManifest::reactivateSourceAfterActivationFailure(
    operation.location, operation.operationId);
  m_pendingDatabaseStorageActivation.reset();
  m_databaseStoragePhase = DatabaseStoragePhase::Idle;
  m_databaseStorageStage.clear();
  m_databaseStorageProgress = -1.0;
  m_databaseStorageCancellable = false;

  const auto settleTerminalFailure = [this]() {
    emit databaseStorageChanged();
    settlePendingScanStartAfterDatabaseFailure(
      QStringLiteral("Database storage recovery failed: %1").arg(m_databaseStorageError));
    // After a failed relocation recovery nothing will reopen the database, so release the reset
    // barrier here.
    settleScanCacheResetAfterReinitialize();
    return true;
  };

  if (!rollback)
  {
    m_databaseStorageError =
      QStringLiteral(
        "The new database failed to activate and the storage manifest could not restore the "
        "source: %1. Recovery detail: %2")
        .arg(activationError, rollback.error());
    return settleTerminalFailure();
  }

  m_database.close();
  QString rebindError;
  if (!m_databaseRebindResolver(m_database, operation.sourceDatabasePath, &rebindError))
  {
    m_databaseStorageError =
      QStringLiteral("The new database failed to activate and the source could not reopen: %1")
        .arg(rebindError);
    return settleTerminalFailure();
  }

  if (operation.location.pendingRelocation
      && operation.location.pendingRelocation->destinationGuardIdentity
      && !recoverPendingDatabaseRelocationAtStartup())
    return settleTerminalFailure();
  m_databaseStorageError =
    QStringLiteral("The new database failed to activate; the original database was restored: %1")
      .arg(activationError);
  emit databaseStorageChanged();
  QTimer::singleShot(0, this, &AppController::startDatabaseInitialization);
  return true;
}

void AppController::onDatabaseInitializationFinished()
{
  QFuture<DatabaseInitResult> databaseInitFuture = m_databaseInitWatcher.future();
  DatabaseInitResult initResult = databaseInitFuture.takeResult();
  if (m_databaseInitControl != nullptr)
  {
    m_databaseInitControl->clearWriter();
    m_databaseInitControl.reset();
  }
  m_databaseInitCancelToken.reset();
  m_databaseInitializing = false;
  emit databaseInitializingChanged();
  if (m_shuttingDown || initResult.cancelled)
  {
    if (initResult.cancelled && !m_shuttingDown && m_scanStartRequestPending)
    {
      settlePendingScanStartAfterDatabaseFailure(
        QStringLiteral("Database initialization was cancelled before scanning could start."));
    }
    ShutdownCoordinator::stopWriter(&initResult.writeCoordinator);
    // Nothing reopens the database now, so release the work that waits for it, or shutdown never
    // ends. The manifest still records an activated relocation and the next start finishes it.
    m_pendingDatabaseStorageActivation.reset();
    m_databaseStoragePhase = DatabaseStoragePhase::Idle;
    m_databaseStorageStage.clear();
    settleStorageMaintenanceAfterReinitialize(
      false, QStringLiteral("Database initialization was cancelled."));
    settleScanCacheResetAfterReinitialize();
    return;
  }

  const auto reportCacheOpenFailure = [this](const QString& error) {
    m_cacheOpenFailed = QFileInfo::exists(m_database.databasePath());
    setStatus(
      m_cacheOpenFailed
        ? QStringLiteral("Couldn't open saved scan data. Try again, or clear saved data.")
        : QStringLiteral("Couldn't find saved scan data. Try again, or choose another folder."));
    // A failed reset ends here too, and its reason says more than the unchanged open error.
    m_databaseStorageError = m_pendingScanIndexResetStatus.isEmpty()
                               ? error
                               : std::exchange(m_pendingScanIndexResetStatus, {});
  };
  if (!initResult.success)
  {
    ShutdownCoordinator::stopWriter(&initResult.writeCoordinator);
    if (!initResult.profileStateHealth.databasePath.isEmpty())
    {
      m_profileStateHealth = initResult.profileStateHealth;
      m_profileStateRevision = initResult.profileStateRevision;
      m_profileConfigurationDigest = initResult.profileConfigurationDigest;
      emit databaseStorageChanged();
    }
    if (recoverSourceAfterActivationFailure(initResult.initErrorMessage))
    {
      return;
    }
    settlePendingScanStartAfterDatabaseFailure(initResult.initErrorMessage);
    qCWarning(dedup::diagnostics::database).noquote()
      << "Database initialization failed:" << initResult.initErrorMessage;
    if (initResult.cacheOpenFailed)
    {
      reportCacheOpenFailure(initResult.initErrorMessage);
    }
    else
    {
      setStatus(
        initResult.profileStateHealth.errorMessage.isEmpty()
          ? QStringLiteral("Couldn't open saved scan data. Restart the app.")
          : QStringLiteral("Couldn't open your saved settings. Restart the app."));
      m_databaseStorageError = initResult.initErrorMessage;
    }
    emit databaseStorageChanged();
    settleStorageMaintenanceAfterReinitialize(false, initResult.initErrorMessage);
    settleScanCacheResetAfterReinitialize();
    return;
  }

  QString initError;
  if (!m_database.initialize(&initError, DatabaseManager::InitializeMode::ReadOnlyExistingSchema))
  {
    ShutdownCoordinator::stopWriter(&initResult.writeCoordinator);
    if (recoverSourceAfterActivationFailure(initError))
    {
      return;
    }
    settlePendingScanStartAfterDatabaseFailure(initError);
    qCWarning(dedup::diagnostics::database).noquote()
      << "Database initialization failed:" << initError;
    reportCacheOpenFailure(initError);
    emit databaseStorageChanged();
    settleStorageMaintenanceAfterReinitialize(false, initError);
    settleScanCacheResetAfterReinitialize();
    return;
  }
  m_dbWriteCoordinator = std::move(initResult.writeCoordinator);
  if (!m_dbWriteCoordinator || !m_dbWriteCoordinator->ready())
  {
    ShutdownCoordinator::stopWriter(&m_dbWriteCoordinator);
    settlePendingScanStartAfterDatabaseFailure(
      QStringLiteral("Database write coordinator failed to initialize."));
    qCWarning(dedup::diagnostics::database).noquote()
      << "Database write coordinator failed to initialize.";
    setStatus(QStringLiteral("Couldn't open saved scan data. Restart the app."));
    settleStorageMaintenanceAfterReinitialize(
      false, QStringLiteral("Database write coordinator failed to initialize."));
    settleScanCacheResetAfterReinitialize();
    return;
  }
  // A new file or lineage changes the tag: prune what no load can adopt, drop the old base, path.
  m_groupsSummaryCacheTag = DuplicateQueryService::groupsSummaryCacheTag(
    m_database.databasePath(), initResult.resultsLineage);
  invalidateGroupsSummary();
  DuplicateQueryService::pruneGroupsSummaries(m_groupsSummaryCacheTag, {}, 2);
  if (m_pendingDatabaseStorageActivation.has_value()
      && m_pendingDatabaseStorageActivation->action == DatabaseStorageAction::Fresh)
  {
    // The new cache has no scan results, and initialization would only skip the reload and leave
    // the old rows and totals on screen. Bump the epoch first so callbacks already queued are
    // ignored.
    ++m_dataEpoch;
    ++m_selectedFilesLoadGeneration;
    ++m_duplicateGroupsLoadGeneration;
    ++m_bulkMarkGeneration;
    cancelDuplicateReconciliation();
    m_pendingDuplicateGroupsLoad = DuplicateGroupsLoadRequest();
    setBulkMarkPendingGroupKey({});
    invalidateGroupsSummary();
    clearGroupFileCaches(true);
    clearGroupMarkStateCache(true);
    m_sessionResultsAvailable = false;
    m_restorePersistedResultsAfterIncompleteScan = false;
    m_duplicateGroupTotalCount = 0;
    m_duplicateGroupTotalCountKnown = true;
    m_lastScanCommitSummary.clear();
    m_scanCommitSummaryPending = false;
    clearDuplicateResultsForNoConfiguredScopes();
    emit duplicateGroupsChanged();
    emit scanCommitSummaryChanged();
  }
  m_profileStateHealth = initResult.profileStateHealth;
  m_profileStateRevision = initResult.profileStateRevision;
  m_profileConfigurationDigest = initResult.profileConfigurationDigest;
  const bool quarantinedScopesUpdated = m_quarantinedScopes != initResult.quarantinedScopes;
  const bool destructiveCapabilityChanged =
    m_trashRecoveryHealthy != initResult.trashRecoveryHealthy
    || m_scopeAuthorizationHealthy != initResult.scopeAuthorizationHealthy
    || quarantinedScopesUpdated
    || m_durableScanRecoveryHealthy != initResult.durableScanRecoveryHealthy;
  m_trashRecoveryHealthy = initResult.trashRecoveryHealthy;
  m_unresolvedTrashHistoryCount = initResult.unresolvedTrashHistoryCount;
  m_scopeAuthorizationHealthy = initResult.scopeAuthorizationHealthy;
  m_quarantinedScopes = initResult.quarantinedScopes;
  m_durableScanRecoveryHealthy = initResult.durableScanRecoveryHealthy;
  if (quarantinedScopesUpdated)
  {
    emit quarantinedScopesChanged();
  }
  if (destructiveCapabilityChanged)
  {
    notifyCanMoveMarkedToTrashDependencyChanged();
  }
  emit trashRecoveryStateChanged();

  m_scopes = initResult.scopes;
  m_excludedScopes = initResult.excludedScopes;
  m_enabledScopes = initResult.enabledScopes;
  m_enabledExcludedScopes = initResult.enabledExcludedScopes;
  m_scopeLocatorExclusions = std::move(initResult.scopeLocatorExclusions);
  std::sort(m_scopes.begin(), m_scopes.end(), [](const QString& lhs, const QString& rhs) {
    return lhs.compare(rhs, Qt::CaseSensitive) < 0;
  });
  std::sort(
    m_excludedScopes.begin(), m_excludedScopes.end(), [](const QString& lhs, const QString& rhs) {
      return lhs.compare(rhs, Qt::CaseSensitive) < 0;
    });
  std::sort(
    m_enabledScopes.begin(), m_enabledScopes.end(), [](const QString& lhs, const QString& rhs) {
      return lhs.compare(rhs, Qt::CaseSensitive) < 0;
    });
  std::sort(
    m_enabledExcludedScopes.begin(),
    m_enabledExcludedScopes.end(),
    [](const QString& lhs, const QString& rhs) { return lhs.compare(rhs, Qt::CaseSensitive) < 0; });

  emit scopesChanged();
  emit excludedScopesChanged();
  emit enabledScopesChanged();
  emit enabledExcludedScopesChanged();
  m_databaseReady = true;
  // The signals above fire while m_databaseReady is still false. Notify again now, or QML buttons
  // keep their startup value.
  emit scanStartStateChanged();
  emit cacheVerificationChanged();
  emit trashRecoveryStateChanged();
  // Recover the saved manual verification before automatic idle maintenance starts. Abandoned runs
  // become Interrupted and get their cursor and counters back from the database.
  recoverManualCacheVerificationRuns();
  if (m_pendingDatabaseStorageActivation.has_value())
  {
    const DatabaseStorageOperationResult operation = *m_pendingDatabaseStorageActivation;
    m_databaseStoragePhase = DatabaseStoragePhase::CleaningSource;
    m_databaseStorageStage = QStringLiteral("Finishing database relocation...");
    emit databaseStorageChanged();

    QString cleanupWarning;
    bool preserveRelocationManifest = false;
    if (operation.location.pendingRelocation
        && !dedup::DatabaseRelocationService::discardActivatedCompatibilityGuard(
          *operation.location.pendingRelocation, &cleanupWarning))
      preserveRelocationManifest = true;
    if (
      !preserveRelocationManifest
      && (operation.action == DatabaseStorageAction::Migrate
          || operation.action == DatabaseStorageAction::Fresh))
    {
      const bool canonicalOldPath =
        storagePathsEqual(operation.sourceDatabasePath, operation.location.defaultDatabasePath)
        || storagePathsEqual(operation.sourceDatabasePath, operation.location.roamingDatabasePath);
      bool sourceAlreadyRemoved = false;
      const auto sourceCleanupIdentity =
        dedup::DatabaseStorageManifest::validateSourceCleanup(
          operation.location, operation.operationId, &sourceAlreadyRemoved);
      if (!sourceCleanupIdentity)
      {
        preserveRelocationManifest = true;
        cleanupWarning =
          QStringLiteral(
            "The inactive source database was retained at '%1' because its physical identity "
            "could not be revalidated: %2")
            .arg(operation.sourceDatabasePath, sourceCleanupIdentity.error());
      }
      else if (
        canonicalOldPath
        // A file at the path of a removed source is the guard from an interrupted cleanup.
        && !(sourceAlreadyRemoved && QFileInfo::exists(operation.sourceDatabasePath))
        && !createFutureSchemaGuard(
          operation.sourceDatabasePath,
          *operation.location.pendingRelocation->sourceDatabaseIdentity,
          &cleanupWarning))
      {
        preserveRelocationManifest = true;
        cleanupWarning = QStringLiteral(
                           "The inactive source database remains authoritative for older "
                           "executables at '%1' because its compatibility guard could not be "
                           "published atomically. %2")
                           .arg(operation.sourceDatabasePath, cleanupWarning);
      }
      else if (
        !canonicalOldPath && !sourceAlreadyRemoved
        && !dedup::DatabaseRelocationService::removeDatabaseAndSidecars(
          operation.sourceDatabasePath,
          *operation.location.pendingRelocation->sourceDatabaseIdentity,
          &cleanupWarning))
      {
        preserveRelocationManifest = true;
        cleanupWarning = QStringLiteral("The inactive source database was retained at '%1'. %2")
                           .arg(operation.sourceDatabasePath, cleanupWarning);
      }
    }
    else if (!preserveRelocationManifest)
    {
      // A finished activation that kept the previous database shows the backup notice again, even
      // if an earlier one was dismissed. Failed or cancelled ones never get here.
      m_databaseStorageNoticeDismissedBackupPath.clear();
      // Only immediate feedback. refreshDatabaseStorageMetrics() below derives the permanent
      // Settings notice from the manifest.
      setBackgroundCleanupInfo(
        QStringLiteral("Previous database retained as an inactive backup at '%1'.")
          .arg(operation.sourceDatabasePath));
    }

    if (!preserveRelocationManifest)
    {
      const auto cleared = dedup::DatabaseStorageManifest::clearPendingRelocation(
        operation.location, operation.operationId);
      if (!cleared)
      {
        cleanupWarning =
          cleanupWarning.isEmpty()
            ? QStringLiteral("Database activated, but relocation recovery state remains: %1")
                .arg(cleared.error())
            : QStringLiteral("%1 %2").arg(cleanupWarning, cleared.error());
      }
    }
    else if (cleanupWarning.isEmpty())
    {
      cleanupWarning = QStringLiteral(
        "Database activated; the relocation recovery manifest was retained for cleanup retry.");
    }
    m_pendingDatabaseStorageActivation.reset();
    m_databaseStoragePhase = DatabaseStoragePhase::Idle;
    m_databaseStorageStage.clear();
    m_databaseStorageProgress = -1.0;
    m_databaseStorageCancellable = false;
    m_databaseStorageError = cleanupWarning;
    refreshDatabaseStorageMetrics();
    emit databaseCandidateChanged();
  }
  else
  {
    refreshDatabaseStorageMetrics();
  }
  const bool resetStateChanged =
    m_scanIndexResetRequired != initResult.schemaUpgradeInfo.resetRequired
    || m_scanIndexCacheBytes != initResult.schemaUpgradeInfo.scanCacheBytes
    || m_scanIndexSourceSchemaVersion != initResult.schemaUpgradeInfo.sourceSchemaVersion
    || m_scanIndexResetInProgress;
  m_scanIndexResetRequired = initResult.schemaUpgradeInfo.resetRequired;
  m_scanIndexResetInProgress = false;
  m_scanIndexCacheBytes = qMax<qint64>(0, initResult.schemaUpgradeInfo.scanCacheBytes);
  m_scanIndexSourceSchemaVersion = qMax(0, initResult.schemaUpgradeInfo.sourceSchemaVersion);
  if (resetStateChanged || m_scanIndexResetRequired)
  {
    emit scanIndexResetStateChanged();
  }
  m_partialResultsRefreshPending = false;
  ++m_partialResultsRefreshGeneration;
  setPartialResultsAvailable(initResult.hasPartialResults);
  m_excludedWorkRepairError = initResult.excludedWorkRepairError;
  // Startup already ran one directory-issue probe, which counts for the first scan so it can start
  // without waiting. That scan uses it up, and later scans probe again.
  m_excludedWorkRepairReadySessionId = 0;
  m_excludedWorkRepairReadyDigest.clear();
  m_directoryIssueRecoveryReadySessionId = 0;
  if (initResult.durableConfigurationStatus.has_value())
  {
    applyDurableConfigurationStatus(*initResult.durableConfigurationStatus);
    if (
      m_excludedWorkRepairError.isEmpty()
      && initResult.partialScanRecoveryWarning.isEmpty()
      && m_directoryIssueSessionId > 0
      && !initResult.excludedWorkMoreRemaining)
    {
      m_excludedWorkRepairReadySessionId = m_directoryIssueSessionId;
      m_excludedWorkRepairReadyDigest =
        initResult.durableConfigurationStatus->session->configurationDigest;
      // A startup pass that ran out of time doesn't count. The first scan continues it before
      // scanning.
      if (
        !initResult.directoryIssueRecovery.has_value()
        || !initResult.directoryIssueRecovery->moreRemaining)
      {
        m_directoryIssueRecoveryReadySessionId = m_directoryIssueSessionId;
      }
    }
  }
  else
  {
    m_hasDurableScanSession = false;
    m_durableSessionFallbackTraversal = false;
    m_durableSessionFallbackDigest.clear();
    m_deferredScanVolumeCount = 0;
    m_deferredScanSummary.clear();
    m_retryDeferredVolumeKeys.clear();
    emit scanFrontierProgressChanged();
    setDirectoryIssueSessionId(0);
    applyScanState(
      ScanPhase::Idle,
      ScanKind::NewBaseline,
      false,
      0,
      0,
      0,
      0);
  }
  m_sessionResultsAvailable = initResult.hasCompletedScanRuns && !resultScopes().isEmpty();
  if (m_scanIndexResetRequired && !m_scanIndexResetDeclined)
  {
    setStatus(
      QStringLiteral("Saved scan data needs a one-time reset. Your settings are kept."));
  }
  else if (m_sessionResultsAvailable)
  {
    setStatus(QStringLiteral("Ready. Loading previous results..."));
    refreshGroupsFromDatabase();
  }
  else
  {
    setStatus(QStringLiteral("Ready. Start a scan to find duplicates."));
  }

  QStringList maintenanceWarnings;
  if (!initResult.quarantinedScopeMessages.isEmpty())
  {
    maintenanceWarnings.push_back(
      QStringLiteral(
        "Detected %1 unavailable or quarantined persisted scope(s). Included scopes remain "
        "configured and are skipped until accessible; quarantined exclusions require correction.")
        .arg(initResult.quarantinedScopeMessages.size()));
  }
  if (!initResult.scopeAuthorizationHealthy)
  {
    maintenanceWarnings.push_back(QStringLiteral(
      "Scope authorization requires attention. Scanning skips unavailable included roots and "
      "fails closed for unsafe exclusions; recycle actions remain disabled until correction."));
  }
  if (!initResult.trashRecoveryWarning.isEmpty())
  {
    maintenanceWarnings.push_back(
      QStringLiteral("Trash recovery requires attention: %1").arg(initResult.trashRecoveryWarning));
  }
  if (!initResult.partialScanRecoveryWarning.isEmpty())
  {
    maintenanceWarnings.push_back(QStringLiteral("Interrupted scan recovery requires attention: %1")
                                    .arg(initResult.partialScanRecoveryWarning));
  }
  else if (initResult.recoveredPartialRows > 0)
  {
    maintenanceWarnings.push_back(
      QStringLiteral(
        "Recovered %1 validated file result(s) from an interrupted scan. "
        "Coverage is partial; displayed matches are rechecked before recycling.")
        .arg(initResult.recoveredPartialRows));
  }
  if (!initResult.profileRecoveryWarning.isEmpty())
  {
    maintenanceWarnings.push_back(initResult.profileRecoveryWarning);
  }
  if (!m_excludedWorkRepairError.isEmpty())
  {
    maintenanceWarnings.push_back(
      QStringLiteral("Excluded scan-work repair requires attention: %1")
        .arg(m_excludedWorkRepairError));
  }
  else if (initResult.excludedWorkRowsRetired > 0)
  {
    maintenanceWarnings.push_back(
      QStringLiteral("Retired %1 stale row(s) beneath enabled exclusions.")
        .arg(initResult.excludedWorkRowsRetired));
  }
  if (!maintenanceWarnings.isEmpty())
  {
    setBackgroundCleanupInfo(maintenanceWarnings.join(QLatin1Char(' ')));
  }

  if (!m_pendingScanIndexResetStatus.isEmpty())
  {
    setStatus(std::exchange(m_pendingScanIndexResetStatus, QString()));
  }

  // Full compaction replaces the cache and then reopens it through normal initialization. End the
  // exclusive operation only after the reopen has succeeded, so no scan, reader or cleanup gets in
  // between.
  settleStorageMaintenanceAfterReinitialize(true);
  settleScanCacheResetAfterReinitialize();

  notifyDirectoryIssueActionsAllowedChanged();
  if (!m_scanIndexResetRequired)
  {
    requestDirectoryIssueCountRefresh();
    requestCacheHealthSummary();
  }

  if (m_scanIndexResetRequired && !m_scanIndexResetDeclined)
  {
    return;
  }
  maybeStartDeferredStorageDiagnostics();
  if (!m_scanStartRequestPending)
  {
    scheduleBackgroundMaintenance();
  }

  if (m_scanStartRequestPending && !m_shuttingDown)
  {
    QMetaObject::invokeMethod(
      this, &AppController::continuePendingScanStart, Qt::QueuedConnection);
  }
}

void AppController::settlePendingScanStartAfterDatabaseFailure(const QString& detail)
{
  if (
    !m_scanStartRequestPending
    && m_scanStartPhase != ScanStartPhase::WaitingForResults)
  {
    return;
  }

  QString reason = detail.trimmed();
  if (reason.isEmpty())
  {
    reason = QStringLiteral("The database could not be initialized.");
  }
  if (!reason.startsWith(QStringLiteral("Database initialization failed:"), Qt::CaseInsensitive)
      && !reason.startsWith(QStringLiteral("Database storage recovery failed:"), Qt::CaseInsensitive))
  {
    reason = QStringLiteral("Database initialization failed: %1").arg(reason);
  }
  rejectScanStart(reason);
}

bool AppController::ensureDatabaseReady(const QString& blockedMessage)
{
  if (m_databaseReady)
  {
    return true;
  }

  setStatus(blockedMessage);
  return false;
}

bool AppController::databaseInitializing() const
{
  return m_databaseInitializing;
}

QString AppController::statusMessage() const
{
  return m_statusMessage;
}

bool AppController::databaseReadersIdle(const QString& allowedOperationId) const
{
  if (m_databaseReadCoordinator)
  {
    if (allowedOperationId.isEmpty())
    {
      if (m_databaseReadCoordinator->activeReaderCount() != 0)
        return false;
    }
    else
      for (const auto& owner : m_databaseReadCoordinator->activeReaders())
      {
        if (owner.kind != DatabaseReadKind::Other
            || (owner.operationId != allowedOperationId
                && !owner.operationId.startsWith(allowedOperationId + QLatin1Char('-'))))
          return false;
      }
  }
  return !m_storageDiagnosticsWatcher.isRunning()
         && !m_storageDiagnosticsLoading
         && !m_cacheHealthSummaryWatcher.isRunning()
         && !m_selectedFilesLoadWatcher.isRunning()
         && !m_selectedFilesLoadCompletionPending
         && !m_duplicateGroupsLoadWatcher.isRunning()
         && !m_duplicateGroupsLoadCompletionPending
         && !m_partialResultsRefreshWatcher.isRunning()
         && !m_partialResultsRefreshCompletionPending
         && !m_excludedScopePruneWatcher.isRunning() && !m_bulkMarkWatcher.isRunning()
         && !m_directoryIssuesLoadWatcher.isRunning()
         && !m_directoryIssueCountWatcher.isRunning()
         && !m_directoryIssueExclusionPreviewWatcher.isRunning()
         && !m_directoryIssueClearWatcher.isRunning()
         && !m_directoryIssueRetryWatcher.isRunning()
         && !m_selectedLocationIndexWatcher.isRunning()
         && !m_selectedLocationIndexCompletionPending
         && !m_selectedLocationPageWatcher.isRunning()
         && !m_selectedLocationPageCompletionPending
         && !m_duplicateReconciliationWatcher.isRunning()
         && !m_duplicateReconciliationCompletionPending;
}

void AppController::recordGuiStallProbeSample(
  const qint64 nowAwakeMs, const qint64 nowCpuMs, const bool debuggerAttached)
{
  const qint64 gapMs = m_guiStallProbeLastTickMs < 0 ? 0 : nowAwakeMs - m_guiStallProbeLastTickMs;
  const qint64 cpuMs = (m_guiStallProbeLastTickMs >= 0 && m_guiStallProbeLastCpuMs >= 0
                        && nowCpuMs >= m_guiStallProbeLastCpuMs)
                         ? nowCpuMs - m_guiStallProbeLastCpuMs
                         : qint64{-1};
  m_guiStallProbeLastTickMs = nowAwakeMs;
  m_guiStallProbeLastCpuMs = nowCpuMs;
  if (gapMs <= kGuiStallWarningGapMs)
  {
    return;
  }
  // At a debugger break the GUI thread uses almost no CPU, so don't log that gap as a stall. Stalls
  // that burn CPU are still reported under a debugger.
  if (debuggerAttached && cpuMs >= 0 && cpuMs < kGuiStallDebuggerPauseCpuThresholdMs
      && cpuMs * 4 < gapMs)
  {
    return;
  }
  QJsonObject fields;
  fields.insert(QStringLiteral("event"), QStringLiteral("gui_thread_stall"));
  fields.insert(QStringLiteral("gap_ms"), gapMs);
  if (cpuMs >= 0)
  {
    fields.insert(QStringLiteral("cpu_ms"), cpuMs);
    fields.insert(
      QStringLiteral("kind"),
      cpuMs * 2 >= gapMs ? QStringLiteral("cpu_bound")
                         : QStringLiteral("blocked_or_suspended"));
  }
  qCWarning(dedup::diagnostics::startup).noquote()
    << QString::fromUtf8(QJsonDocument(fields).toJson(QJsonDocument::Compact));
}

void AppController::copyTextToClipboard(const QString& text) const
{
  if (QClipboard* clipboard = QGuiApplication::clipboard())
  {
    clipboard->setText(text);
  }
}

QString AppController::formatBytesForUi(qint64 bytes) const
{
  return formatBytes(bytes);
}

QString AppController::formatCountForUi(const qint64 value) const
{
  return QLocale::system().toString(value);
}

bool AppController::advanceDataEpoch(const bool preserveGroupsSummary)
{
  const quint64 nextEpoch = m_dataEpoch + 1;
  if (m_scanControl)
  {
    if (!m_scanControl->requestCancellationAndSetAuthorizationEpoch(nextEpoch))
    {
      setStatus(
        QStringLiteral("The scan is finishing. Try again in a moment."));
      return false;
    }
    if (!m_cancelScanDiagnosticPublished)
    {
      m_cancelScanDiagnosticPublished = true;
      QJsonObject fields;
      fields.insert(QStringLiteral("cancellation_origin"), QStringLiteral("configuration"));
      fields.insert(
        QStringLiteral("termination_reason"),
        scanTerminationReasonName(dedup::ScanTerminationReason::AuthorizationInvalidation));
      logScanDiagnosticEvent(
        m_activeScanOperationId,
        m_activeScanSchedulingMode,
        QStringLiteral("scan_cancel_requested"),
        std::move(fields));
    }
    setScanTermination(
      dedup::ScanTerminationReason::AuthorizationInvalidation,
      dedup::ScanCancellationOrigin::ConfigurationMutation);
    m_dataEpoch = nextEpoch;
  }
  else
  {
    m_dataEpoch = nextEpoch;
  }
  if (!preserveGroupsSummary)
  {
    invalidateGroupsSummary();
  }
  if (m_selectedFilesLoadCancelToken)
  {
    m_selectedFilesLoadCancelToken->store(true);
  }
  if (!preserveGroupsSummary && m_duplicateGroupsLoadCancelToken)
  {
    m_duplicateGroupsLoadCancelToken->store(true);
  }
  if (m_partialResultsRefreshCancelToken)
  {
    m_partialResultsRefreshCancelToken->store(true, std::memory_order_release);
  }
  if (m_bulkMarkCancelToken)
  {
    m_bulkMarkCancelToken->store(true);
  }
  ++m_selectedFilesLoadGeneration;
  ++m_duplicateGroupsLoadGeneration;
  ++m_partialResultsRefreshGeneration;
  ++m_bulkMarkGeneration;
  return true;
}

void AppController::setStatus(const QString& message)
{
  if (message == m_statusMessage)
  {
    return;
  }
  const bool terminalWaitDetailWasCurrent =
    !m_scanTerminalWaitDetail.isEmpty()
    && m_scanTerminalWaitDetailStatusRevision == m_statusRevision;
  ++m_statusRevision;
  m_statusMessage = message;
  emit statusMessageChanged();
  // The wait detail belongs to the status revision that set it. When another status replaces that
  // revision, update the binding. The raw detail is still there for diagnostics until the next scan
  // clears it.
  if (terminalWaitDetailWasCurrent)
  {
    emit scanTerminationChanged();
  }
}

bool AppController::pathContains(const QString& parentPath, const QString& childPath)
{
  return dedup::pathContains(parentPath, childPath);
}

QString AppController::normalizePathForCompare(const QString& path)
{
  return dedup::normalizePathForCompare(path);
}

QString AppController::normalizeThemeMode(const QString& raw)
{
  const QString cleaned = raw.trimmed().toLower();
  if (cleaned == QStringLiteral("light"))
  {
    return QStringLiteral("light");
  }
  if (cleaned == QStringLiteral("dark"))
  {
    return QStringLiteral("dark");
  }
  return QStringLiteral("system");
}

QString AppController::applySavedThemeModeFromSettings()
{
  const QString normalized =
    normalizeThemeMode(QSettings().value(QStringLiteral("Appearance/ThemeMode")).toString());
  applyQtColorSchemeForThemeMode(normalized);
  return normalized;
}

QString AppController::themeMode() const
{
  return m_themeMode;
}

void AppController::setThemeMode(const QString& mode)
{
  const QString normalized = normalizeThemeMode(mode);
  if (m_themeMode == normalized)
  {
    return;
  }
  m_themeMode = normalized;
  QSettings().setValue(QStringLiteral("Appearance/ThemeMode"), m_themeMode);
  applyQtColorSchemeForThemeMode(m_themeMode);
  emit themeModeChanged();
}
