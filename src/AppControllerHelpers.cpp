#include "AppControllerInternal.h"

#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"

#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QScopeGuard>
#include <QtCore/QThreadPool>
#include <algorithm>
#include <limits>
#include <utility>

namespace app_controller_internal {
namespace {

bool acquireDatabaseQueryHelperSlot(const std::shared_ptr<std::atomic_bool>& cancellationToken)
{
  // Every caller is a QtConcurrent job; parking its pool thread here would
  // starve the other pool jobs while the one helper slot is busy.
  QThreadPool::globalInstance()->releaseThread();
  const auto reservePoolThread =
    qScopeGuard([]() { QThreadPool::globalInstance()->reserveThread(); });
  while (true)
  {
    if (cancellationToken && cancellationToken->load(std::memory_order_acquire))
    {
      return false;
    }
    if (databaseQueryHelperSemaphore().tryAcquire(1, 50))
    {
      return true;
    }
  }
}

}  // namespace

qint64 checkedCountWithBaseline(const qint64 processed, const qint64 baseline) noexcept
{
  const qint64 safeProcessed = qMax<qint64>(0, processed);
  const qint64 safeBaseline = qMax<qint64>(0, baseline);
  return safeProcessed > std::numeric_limits<qint64>::max() - safeBaseline
           ? std::numeric_limits<qint64>::max()
           : safeBaseline + safeProcessed;
}

bool isPauseAcknowledgementStage(const QString& stage)
{
  // ScanWorker emits this stable control message from its cooperative pause
  // wait.  Discovery/validation progress arriving after the request is not an
  // acknowledgement and must not make the UI claim that the scan is paused.
  return stage.trimmed().startsWith(
    QStringLiteral("Paused. Resume to continue."), Qt::CaseInsensitive);
}

QSemaphore& databaseQueryHelperSemaphore()
{
  // One disposable helper may own a live-database snapshot at a time.  Jobs
  // waiting here have not opened SQLite and therefore cannot pin the WAL.
  static QSemaphore semaphore(1);
  return semaphore;
}

std::optional<dedup::OperationError> databaseQueryHelperError(
  const dedup::OperationContext& context,
  const QString& message,
  const bool retryable)
{
  return dedup::OperationError{
    dedup::OperationErrorDomain::Database,
    dedup::OperationErrorCode::QueryFailed,
    context.operationId,
    message,
    retryable};
}

std::optional<DatabaseReadLease> acquireDatabaseQueryReadLease(
  const std::shared_ptr<DatabaseReadCoordinator>& coordinator,
  const DatabaseReadKind kind,
  const dedup::OperationContext& context)
{
  if (!coordinator)
  {
    return std::nullopt;
  }
  const std::weak_ptr<std::atomic_bool> weakCancellation = context.cancellationToken;
  return coordinator->tryAcquire(
    kind,
    context.operationId,
    static_cast<qint64>(context.dataEpoch),
    [weakCancellation]() {
      if (const auto cancellation = weakCancellation.lock())
      {
        cancellation->store(true, std::memory_order_release);
      }
    });
}

dedup::DatabaseQueryHelperClient::Result runDatabaseQueryHelper(
  dedup::DatabaseQueryHelperRequest request,
  const DatabaseReadKind kind,
  const dedup::OperationContext& context,
  const std::shared_ptr<DatabaseReadCoordinator>& coordinator)
{
  dedup::DatabaseQueryHelperClient::Result result;
  if (!acquireDatabaseQueryHelperSlot(context.cancellationToken))
  {
    result.cancelled = true;
    result.errorCode = dedup::DatabaseQueryHelperClient::ErrorCode::Cancelled;
    result.errorMessage = QStringLiteral("The database query was cancelled before it started.");
    return result;
  }
  const auto releaseSlot = qScopeGuard([]() { databaseQueryHelperSemaphore().release(); });
  auto lease = acquireDatabaseQueryReadLease(coordinator, kind, context);
  if (coordinator && !lease.has_value())
  {
    result.cancelled = true;
    result.errorCode = dedup::DatabaseQueryHelperClient::ErrorCode::Cancelled;
    result.errorMessage = QStringLiteral(
      "The database query was deferred while scan progress was being saved.");
    return result;
  }

  request.operationId = context.operationId;
  request.dataEpoch = context.dataEpoch;
  dedup::DatabaseQueryHelperClient::Options helperOptions;
  if (request.operation == dedup::DatabaseQueryHelperOperation::LoadGroups)
    helperOptions.wallTimeoutMs = dedup::kDatabaseQueryHelperGroupsLoadWallTimeoutMs;
  const auto isDirectoryIssueOperation = [&request]() {
    return request.operation == dedup::DatabaseQueryHelperOperation::LoadDirectoryIssuePage
           || request.operation == dedup::DatabaseQueryHelperOperation::CountDirectoryIssues
           || request.operation == dedup::DatabaseQueryHelperOperation::LoadDirectoryIssuePreview;
  };
  if (isDirectoryIssueOperation())
  {
    helperOptions.wallTimeoutMs =
      dedup::kDatabaseQueryHelperDirectoryIssueTimeoutMs;
    helperOptions.startTimeoutMs =
      qMin(helperOptions.startTimeoutMs, dedup::kDatabaseQueryHelperStartTimeoutMs);
    helperOptions.cancellationGraceMs =
      qMin(helperOptions.cancellationGraceMs, dedup::kDatabaseQueryHelperCancellationGraceMs);
  }
  const dedup::DatabaseQueryHelperClient client(helperOptions);
  result = client.run(
    request,
    context.cancellationToken.get(),
    {},
    [&lease](const qint64 processId) {
      if (lease.has_value())
        static_cast<void>(lease->updateProcessIdentity(processId));
    });
  return result;
}

DuplicateQueryService::FilesResult loadFilesWithDatabaseQueryHelper(
  const DuplicateQueryService::FilesRequest& request,
  const DatabaseReadKind kind,
  const std::shared_ptr<DatabaseReadCoordinator>& coordinator)
{
  dedup::DatabaseQueryHelperRequest helperRequest;
  helperRequest.operation = kind == DatabaseReadKind::BulkMark
                              ? dedup::DatabaseQueryHelperOperation::LoadBulkFiles
                              : dedup::DatabaseQueryHelperOperation::LoadFiles;
  helperRequest.databasePath = request.databasePath;
  helperRequest.scopes = request.scopes;
  helperRequest.excludedScopes = request.excludedScopes;
  helperRequest.maxFiles = request.maxFiles;
  helperRequest.group = request.group;
  const auto helper =
    runDatabaseQueryHelper(std::move(helperRequest), kind, request.context, coordinator);
  DuplicateQueryService::FilesResult result;
  result.cancelled = helper.cancelled;
  result.files = helper.files;
  if (!helper.success && !helper.cancelled)
  {
    result.error = databaseQueryHelperError(request.context, helper.errorMessage);
  }
  return result;
}

void releaseDatabaseReadBarrierSession(
  const std::shared_ptr<AppController::DatabaseReadBarrierSession>& session)
{
  if (!session)
  {
    return;
  }
  std::shared_ptr<DatabaseReadBarrier> barrier;
  {
    std::lock_guard lock(session->mutex);
    barrier = std::exchange(session->barrier, {});
    session->appReadersDrained = false;
    session->request = {};
  }
  if (barrier)
  {
    barrier->release();
  }
}

QString scanTerminationReasonName(const dedup::ScanTerminationReason reason)
{
  switch (reason)
  {
    case dedup::ScanTerminationReason::Completed:
      return QStringLiteral("completed");
    case dedup::ScanTerminationReason::PartialCoverage:
      return QStringLiteral("partial-coverage-blocked");
    case dedup::ScanTerminationReason::PartialCoverageBlocked:
      return QStringLiteral("external-reader-partial-coverage");
    case dedup::ScanTerminationReason::UserCancellation:
      return QStringLiteral("user-cancellation");
    case dedup::ScanTerminationReason::InternalAbort:
      return QStringLiteral("internal-abort");
    case dedup::ScanTerminationReason::Shutdown:
      return QStringLiteral("shutdown");
    case dedup::ScanTerminationReason::AuthorizationInvalidation:
      return QStringLiteral("authorization-invalidation");
    case dedup::ScanTerminationReason::PreparedSlotTimeout:
      return QStringLiteral("prepared-slot-timeout");
    case dedup::ScanTerminationReason::AutomaticConsistencyContinuation:
      return QStringLiteral("consistency-continuation-required");
    case dedup::ScanTerminationReason::Error:
      return QStringLiteral("error");
    case dedup::ScanTerminationReason::None:
      break;
  }
  return QStringLiteral("none");
}

QString scanCancellationOriginName(const dedup::ScanCancellationOrigin origin)
{
  switch (origin)
  {
    case dedup::ScanCancellationOrigin::User:
      return QStringLiteral("user");
    case dedup::ScanCancellationOrigin::ControlledShutdown:
      return QStringLiteral("shutdown");
    case dedup::ScanCancellationOrigin::ConfigurationMutation:
      return QStringLiteral("configuration-mutation");
    case dedup::ScanCancellationOrigin::AuthorizationInvalidation:
      return QStringLiteral("authorization-invalidation");
    case dedup::ScanCancellationOrigin::InternalSafetyAbort:
      return QStringLiteral("internal");
    case dedup::ScanCancellationOrigin::None:
      break;
  }
  return QStringLiteral("none");
}

bool storagePathsEqual(const QString& lhs, const QString& rhs)
{
#ifdef Q_OS_WIN
  constexpr Qt::CaseSensitivity sensitivity = Qt::CaseInsensitive;
#else
  constexpr Qt::CaseSensitivity sensitivity = Qt::CaseSensitive;
#endif
  return QDir::cleanPath(QFileInfo(lhs).absoluteFilePath())
           .compare(QDir::cleanPath(QFileInfo(rhs).absoluteFilePath()), sensitivity)
         == 0;
}

QString scanSchedulingModeName(const dedup::ScanSchedulingMode mode)
{
  return mode == dedup::ScanSchedulingMode::Cleanup ? QStringLiteral("cleanup")
                                                    : QStringLiteral("deduplicate");
}

void logScanDiagnosticEvent(
  const QString& operationId,
  const dedup::ScanSchedulingMode mode,
  const QString& eventName,
  QJsonObject fields)
{
  if (operationId.isEmpty())
  {
    return;
  }

  fields.insert(QStringLiteral("event"), eventName);
  fields.insert(QStringLiteral("mode"), scanSchedulingModeName(mode));
  const dedup::diagnostics::OperationScope operation(operationId);
  qCInfo(dedup::diagnostics::scan).noquote()
    << QString::fromUtf8(QJsonDocument(fields).toJson(QJsonDocument::Compact));
}

void logDuplicateGroupsDiagnostic(
  const QString& operationId, const QString& eventName, QJsonObject fields)
{
  if (operationId.isEmpty())
  {
    return;
  }
  fields.insert(QStringLiteral("event"), eventName);
  const dedup::diagnostics::OperationScope operation(operationId);
  qCInfo(dedup::diagnostics::database).noquote()
    << QString::fromUtf8(QJsonDocument(fields).toJson(QJsonDocument::Compact));
}

// Runs recovery load/apply steps on the serialized writer while filesystem
// probes stay on the calling thread.
dedup::DirectoryIssueWriterRunner directoryIssueWriterRunner(
  std::shared_ptr<DbWriteCoordinator> coordinator, std::stop_token stopToken)
{
  return [coordinator = std::move(coordinator), stopToken = std::move(stopToken)](
           const std::function<void(QSqlDatabase&)>& work) {
    coordinator
      ->submitCancellable(
        [&work](QSqlDatabase& database) {
          work(database);
          return true;
        },
        stopToken,
        DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion)
      .get();
  };
}

void logDirectoryIssueRecovery(
  const QString& trigger, const dedup::DirectoryIssueRetryResult& result)
{
  QJsonObject fields;
  fields.insert(QStringLiteral("event"), QStringLiteral("directory_issue_recovery"));
  fields.insert(QStringLiteral("trigger"), trigger);
  fields.insert(QStringLiteral("requeued"), result.retried);
  fields.insert(QStringLiteral("missing"), result.missing);
  fields.insert(QStringLiteral("superseded"), result.superseded);
  fields.insert(QStringLiteral("failed"), result.failed);
  fields.insert(QStringLiteral("pending"), result.pending);
  fields.insert(QStringLiteral("more_remaining"), result.moreRemaining);
  fields.insert(
    QStringLiteral("unavailable_scopes"), QJsonArray::fromStringList(result.unavailableScopes));
  fields.insert(
    QStringLiteral("circuit_scopes"), QJsonArray::fromStringList(result.circuitBrokenScopes));
  qCInfo(dedup::diagnostics::scan).noquote()
    << QString::fromUtf8(QJsonDocument(fields).toJson(QJsonDocument::Compact));
}

QString formatBytes(qint64 bytes)
{
  if (bytes < 0)
  {
    return QStringLiteral("Unknown");
  }
  static const QStringList units = {
    QStringLiteral("B"),
    QStringLiteral("KB"),
    QStringLiteral("MB"),
    QStringLiteral("GB"),
    QStringLiteral("TB")};

  auto value = static_cast<double>(bytes);
  int unitIndex = 0;
  while (value >= 1024.0 && unitIndex < units.size() - 1)
  {
    value /= 1024.0;
    unitIndex += 1;
  }

  if (unitIndex == 0)
  {
    return QStringLiteral("%1 %2").arg(bytes).arg(units.at(unitIndex));
  }
  return QStringLiteral("%1 %2").arg(QString::number(value, 'f', 2)).arg(units.at(unitIndex));
}

QString fileNameFromPath(const QString& path)
{
  // Avoid constructing QFileInfo just to extract the filename; this is called from sort
  // comparators that run O(N log N) times, so the QFileInfo overhead adds up quickly.
  const qsizetype sepFwd = path.lastIndexOf(QLatin1Char('/'));
  const qsizetype sepBack = path.lastIndexOf(QLatin1Char('\\'));
  const qsizetype sep = qMax(sepFwd, sepBack);
  return sep < 0 ? path : path.mid(sep + 1);
}

QString parentPathFromPath(const QString& path)
{
  const qsizetype sepFwd = path.lastIndexOf(QLatin1Char('/'));
  const qsizetype sepBack = path.lastIndexOf(QLatin1Char('\\'));
  const qsizetype sep = qMax(sepFwd, sepBack);
  if (sep < 0)
  {
    return {};
  }
  if (sep == 0)
  {
    return path.left(1);
  }
  if (sep == 2 && path.size() > 2 && path.at(1) == QLatin1Char(':'))
  {
    return path.left(3);
  }
  return QDir::cleanPath(path.left(sep));
}

int boundedIntFromSize(qsizetype size) noexcept
{
  return static_cast<int>(
    std::clamp(size, qsizetype{0}, static_cast<qsizetype>(std::numeric_limits<int>::max())));
}

QString thumbnailIdFromPath(const QString& path)
{
  return QString::fromLatin1(
    path.toUtf8().toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

void appendApplicationDirectoryProtection(
  const QStringList& includedScopes, QStringList* excludedScopes)
{
  if (excludedScopes == nullptr)
  {
    return;
  }
  for (const QString& applicationDirectory : dedup::intrinsicApplicationDirectoryPrefixes())
  {
    const bool covered = std::ranges::any_of(includedScopes, [&](const QString& scope) {
      return dedup::pathContains(scope, applicationDirectory);
    });
    if (!covered)
    {
      continue;
    }
    const QString applicationKey = dedup::normalizePathForCompare(applicationDirectory);
    const bool alreadyPresent = std::ranges::any_of(*excludedScopes, [&](const QString& scope) {
      return dedup::normalizePathForCompare(scope) == applicationKey;
    });
    if (!alreadyPresent)
    {
      excludedScopes->push_back(applicationDirectory);
    }
  }
}

std::optional<dedup::DiscoverySessionSeed> discoveryConfigurationForAuthorization(
  const dedup::ScopeAuthorizationResult& authorization,
  const QStringList& excludedScopes,
  const dedup::MediaMode mediaMode,
  const quint64 authorizationEpoch)
{
  // Scan exclusions are path rules. A separate destructive-capability refresh
  // may include physical exclusions, but their availability must not determine
  // whether the scan's included-root contract can be used.
  if (authorization.completion != dedup::ScopeAuthorizationCompletion::Completed
      || !authorization.snapshot
      || std::ranges::any_of(authorization.quarantinedScopes, [](const auto& scope) {
           return scope.kind == dedup::PersistedScopeKind::Included;
         }))
  {
    return std::nullopt;
  }

  dedup::DiscoverySessionSeed seed;
  seed.mediaMode = mediaMode;
  seed.authorizationEpoch = authorizationEpoch;
  int includedOrdinal = 0;
  int excludedOrdinal = 0;
  seed.scopes.reserve(static_cast<qsizetype>(authorization.authorizedScopes().size()));
  for (const dedup::AuthorizedScope& scope : authorization.authorizedScopes())
  {
    if (scope.kind() != dedup::PersistedScopeKind::Included)
    {
      continue;
    }
    const auto pathKey =
      dedup::binaryPathKeyForDatabase(QStringView(scope.locator()));
    if (!pathKey.has_value())
    {
      return std::nullopt;
    }
    const QByteArray volumeSerial =
      dedup::volumeSerialBytes(scope.identity().volumeSerial);
    const QByteArray fileId = dedup::fileIdBytes(scope.identity().fileId);
    if (volumeSerial.size() != 8 || fileId.size() != 16)
    {
      return std::nullopt;
    }
    seed.scopes.push_back(dedup::DiscoveryScopeSeed{
      .scopeKind = 0,
      .ordinal = includedOrdinal++,
      .locator = scope.locator(),
      .pathKey = *pathKey,
      .rootVolumeSerial = volumeSerial,
      .rootFileId = fileId,
      .volumeKey = volumeSerial,
      .enabled = true,
    });
  }
  for (const QString& locator : excludedScopes)
  {
    const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(locator));
    if (!pathKey.has_value())
    {
      return std::nullopt;
    }
    seed.scopes.push_back(dedup::DiscoveryScopeSeed{
      .scopeKind = 1,
      .ordinal = excludedOrdinal++,
      .locator = locator,
      .pathKey = *pathKey,
      .rootVolumeSerial = QByteArray(8, '\0'),
      .rootFileId = QByteArray(16, '\0'),
      .volumeKey = QByteArrayLiteral("locator-only"),
      .enabled = true,
      .locatorOnly = true,
    });
  }
  seed.configurationDigest =
    dedup::DurableScanState::configurationDigest(mediaMode, seed.scopes);
  return seed;
}

std::optional<dedup::DiscoveryConfigurationStatus> classifyApplicationScanConfiguration(
  DatabaseManager& database,
  const dedup::DiscoverySessionSeed& desired,
  QString* errorMessage)
{
  // Do not revive an older Both session behind a newer single-media scan.
  // Single-media frontiers are discarded on the next accepted scan start.
  QString latestError;
  const auto latest = database.latestDurableScanSession(&latestError);
  if (!latestError.isEmpty())
  {
    if (errorMessage != nullptr)
      *errorMessage = latestError;
    return std::nullopt;
  }
  if (latest && latest->mediaMode != dedup::MediaMode::Both)
  {
    dedup::DiscoveryConfigurationStatus status;
    status.session = latest;
    status.compatibility = dedup::DiscoveryConfigurationCompatibility::RestartAffected;
    return status;
  }
  return database.classifyDurableScanConfiguration(desired, errorMessage);
}

QString countPhraseForStatus(const qint64 count, const QString& singular, const QString& plural)
{
  return QStringLiteral("%1 %2").arg(QString::number(count), count == 1 ? singular : plural);
}

}  // namespace app_controller_internal
