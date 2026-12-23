#include "DatabaseRelocationHelperProtocol.h"
#include "DatabaseSchema.h"
#include "DatabaseStorageLocation.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QScopeGuard>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <atomic>
#include <array>
#include <cstdio>
#include <tuple>

#include <fcntl.h>
#include <io.h>

namespace {

using Event = dedup::DatabaseRelocationHelperEvent;
using EventType = dedup::DatabaseRelocationHelperEventType;
using Operation = dedup::DatabaseRelocationHelperOperation;
using Service = dedup::DatabaseRelocationService;

bool writeEvent(const Event& event)
{
  auto encoded = dedup::encodeDatabaseRelocationHelperEvent(event);
  if (!encoded)
  {
    return false;
  }
  encoded->append('\n');
  return std::fwrite(encoded->constData(), 1, static_cast<std::size_t>(encoded->size()), stdout)
           == static_cast<std::size_t>(encoded->size())
         && std::fflush(stdout) == 0;
}

QByteArray readBoundedRequest()
{
  QByteArray bytes;
  bytes.reserve(4096);
  char buffer[4096];
  while (true)
  {
    const std::size_t read = std::fread(buffer, 1, sizeof(buffer), stdin);
    if (read > 0)
    {
      if (
        bytes.size() + static_cast<qsizetype>(read)
        > dedup::kDatabaseRelocationHelperMaxRequestBytes)
      {
        return {};
      }
      bytes.append(buffer, static_cast<qsizetype>(read));
    }
    if (read < sizeof(buffer))
    {
      if (std::ferror(stdin) != 0)
      {
        return {};
      }
      break;
    }
  }
  return bytes.trimmed();
}

std::expected<void, QString>
  validateTargetDoesNotAliasSource(const QString& source, const QString& target)
{
  // The user picks another database when the current one is missing.
  if (!QFileInfo::exists(source))
  {
    return {};
  }
  auto sourceIdentity = dedup::DatabaseStorageManifest::capturePhysicalIdentity(source, false);
  if (!sourceIdentity)
  {
    return std::unexpected(
      QStringLiteral("Cannot reauthorize the authoritative source: %1").arg(sourceIdentity.error()));
  }
  auto targetIdentity = dedup::DatabaseStorageManifest::capturePhysicalIdentity(target, false);
  if (!targetIdentity)
  {
    return std::unexpected(
      QStringLiteral("Cannot reauthorize the prepared database: %1").arg(targetIdentity.error()));
  }
  if (sourceIdentity->sameObject(*targetIdentity))
  {
    return std::unexpected(
      QStringLiteral("The prepared database is a physical alias of the source database."));
  }
  return {};
}

std::expected<void, QString> validateExpectedIdentity(
  const QString& path,
  const bool directory,
  const std::optional<dedup::DatabaseStoragePhysicalIdentity>& expected,
  const QString& role)
{
  if (!expected.has_value())
  {
    return {};
  }
  auto actual = dedup::DatabaseStorageManifest::capturePhysicalIdentity(path, directory);
  if (!actual)
  {
    return std::unexpected(
      QStringLiteral("Cannot reauthorize the %1: %2").arg(role, actual.error()));
  }
  if (!actual->sameObject(*expected))
  {
    return std::unexpected(
      QStringLiteral("The %1 is not the manifest-authorized physical object.").arg(role));
  }
  return {};
}

std::expected<void, QString> requireSourceAuthorization(
  const dedup::DatabaseRelocationHelperRequest& request)
{
  if (
    !request.identityAuthorization.sourceDatabaseIdentity.has_value()
    || !request.identityAuthorization.sourceParentIdentity.has_value())
  {
    return std::unexpected(
      QStringLiteral("The helper request omitted required source identity authorization."));
  }
  auto source = validateExpectedIdentity(
    request.sourceDatabasePath,
    false,
    request.identityAuthorization.sourceDatabaseIdentity,
    QStringLiteral("authoritative source database"));
  if (!source)
  {
    return source;
  }
  return validateExpectedIdentity(
    QFileInfo(request.sourceDatabasePath).absolutePath(),
    true,
    request.identityAuthorization.sourceParentIdentity,
    QStringLiteral("source parent directory"));
}

std::expected<void, QString> enforceRequestedDatabaseBudget(
  const QString& path,
  const dedup::DatabaseRelocationHelperResourceBudget& budget,
  const QString& role)
{
  auto size = Service::inspectDatabaseSize(path);
  if (!size)
  {
    return std::unexpected(
      QStringLiteral("The %1 failed bounded SQLite header inspection: %2")
        .arg(role, size.error()));
  }
  if (
    size->fileBytes > budget.maximumDatabaseBytes
    || size->logicalBytes > budget.maximumDatabaseBytes)
  {
    return std::unexpected(
      QStringLiteral("The %1 exceeds the requested %2-byte relocation budget.")
        .arg(role)
        .arg(budget.maximumDatabaseBytes));
  }
  if (size->pageCount > budget.maximumDatabasePages)
  {
    return std::unexpected(
      QStringLiteral("The %1 exceeds the requested %2-page relocation budget.")
        .arg(role)
        .arg(budget.maximumDatabasePages));
  }
  return {};
}

std::expected<Service::PreparedRelocation, QString>
  reconstructPrepared(const dedup::DatabaseRelocationHelperRequest& request)
{
  const QFileInfo source(request.sourceDatabasePath);
  const QFileInfo temporary(request.temporaryDatabasePath);
  const QFileInfo destination(request.destinationDatabasePath);
  if (!source.exists() || !source.isFile() || source.isSymLink())
  {
    return std::unexpected(QStringLiteral("The authoritative source is unavailable."));
  }
  if (!temporary.exists() || !temporary.isFile() || temporary.isSymLink())
  {
    return std::unexpected(QStringLiteral("The prepared database is unavailable."));
  }
  if (destination.exists() && !request.identityAuthorization.destinationGuardIdentity)
  {
    return std::unexpected(QStringLiteral("The destination database already exists."));
  }
  for (const QString& sidecar : Service::sqliteSidecarPaths(request.sourceDatabasePath))
  {
    if (QFileInfo::exists(sidecar))
    {
      return std::unexpected(
        QStringLiteral("The authoritative source has an SQLite sidecar and is not closed."));
    }
  }

  Service::PreparedRelocation prepared;
  prepared.prepared = true;
  prepared.sourceAuthoritative = true;
  prepared.mode = request.mode;
  prepared.sourceDatabasePath = source.absoluteFilePath();
  prepared.temporaryDatabasePath = temporary.absoluteFilePath();
  prepared.destinationDatabasePath = destination.absoluteFilePath();
  prepared.destinationGuardIdentity = request.identityAuthorization.destinationGuardIdentity;
  prepared.sourceBytes = source.size();
  prepared.destinationBytes = temporary.size();

  auto sourceIdentity =
    dedup::DatabaseStorageManifest::capturePhysicalIdentity(prepared.sourceDatabasePath, false);
  auto sourceParent = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
    source.absolutePath(), true);
  auto destinationParent = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
    destination.absolutePath(), true);
  auto temporaryIdentity =
    dedup::DatabaseStorageManifest::capturePhysicalIdentity(prepared.temporaryDatabasePath, false);
  if (!sourceIdentity)
  {
    return std::unexpected(sourceIdentity.error());
  }
  if (!sourceParent)
  {
    return std::unexpected(sourceParent.error());
  }
  if (!destinationParent)
  {
    return std::unexpected(destinationParent.error());
  }
  if (!temporaryIdentity)
  {
    return std::unexpected(temporaryIdentity.error());
  }
  if (sourceIdentity->sameObject(*temporaryIdentity))
  {
    return std::unexpected(
      QStringLiteral("The prepared database is a physical alias of the source database."));
  }
  if (
    auto authorized = validateExpectedIdentity(
      prepared.sourceDatabasePath,
      false,
      request.identityAuthorization.sourceDatabaseIdentity,
      QStringLiteral("authoritative source database"));
    !authorized)
  {
    return std::unexpected(authorized.error());
  }
  if (
    auto authorized = validateExpectedIdentity(
      source.absolutePath(),
      true,
      request.identityAuthorization.sourceParentIdentity,
      QStringLiteral("source parent directory"));
    !authorized)
  {
    return std::unexpected(authorized.error());
  }
  if (
    auto authorized = validateExpectedIdentity(
      destination.absolutePath(),
      true,
      request.identityAuthorization.destinationParentIdentity,
      QStringLiteral("destination parent directory"));
    !authorized)
  {
    return std::unexpected(authorized.error());
  }
  if (
    auto authorized = validateExpectedIdentity(
      prepared.temporaryDatabasePath,
      false,
      request.identityAuthorization.temporaryDatabaseIdentity,
      QStringLiteral("prepared database"));
    !authorized)
  {
    return std::unexpected(authorized.error());
  }
  prepared.sourceDatabaseIdentity = *sourceIdentity;
  prepared.sourceParentIdentity = *sourceParent;
  prepared.destinationParentIdentity = *destinationParent;
  prepared.preparedDatabaseIdentity = *temporaryIdentity;
  return prepared;
}

Event validationEvent(const Service::ValidationResult& validation)
{
  Event event;
  event.type = EventType::Result;
  event.success = validation.valid;
  event.stage = QStringLiteral("Validating database");
  event.errorMessage = validation.errorMessage;
  event.schemaVersion = validation.schemaVersion;
  event.rowCounts = validation.rowCounts;
  return event;
}

Event candidateEvent(
  const Service::CandidateInspection& inspection,
  const std::optional<Service::ValidationResult>& validation = std::nullopt)
{
  Event event;
  event.type = EventType::Result;
  event.success = inspection.acceptable && (!validation.has_value() || validation->valid);
  event.candidateExists = !inspection.destinationDatabasePath.isEmpty()
                          && QFileInfo::exists(inspection.destinationDatabasePath);
  event.candidateAcceptable = inspection.acceptable;
  event.sourceDatabasePath = inspection.sourceDatabasePath;
  event.destinationDirectory = inspection.destinationDirectory;
  event.destinationDatabasePath = inspection.destinationDatabasePath;
  event.fileSystem = inspection.fileSystem;
  event.sourceBytes = inspection.sourceBytes;
  event.requiredBytes = inspection.requiredBytes;
  event.availableBytes = inspection.availableBytes;
  event.warningMessage = inspection.warningMessage;
  event.stage = event.success ? QStringLiteral("Candidate validated")
                              : QStringLiteral("Candidate validation failed");
  event.errorMessage = !inspection.errorMessage.isEmpty()
                         ? inspection.errorMessage
                         : (validation.has_value() ? validation->errorMessage : QString());
  if (validation.has_value())
  {
    event.schemaVersion = validation->schemaVersion;
    event.rowCounts = validation->rowCounts;
  }
  return event;
}

Event checkpointDatabase(const dedup::DatabaseRelocationHelperRequest& request)
{
  Event result;
  result.type = EventType::Result;
  result.sourceDatabasePath = request.sourceDatabasePath;
  result.stage = QStringLiteral("Checkpointing source database");

  if (!QFileInfo::exists(request.sourceDatabasePath))
  {
    result.errorMessage = QStringLiteral("The source database is unavailable for checkpointing.");
    return result;
  }
  if (
    auto budget = enforceRequestedDatabaseBudget(
      request.sourceDatabasePath, request.resourceBudget, QStringLiteral("source database"));
    !budget)
  {
    result.errorMessage = budget.error();
    return result;
  }
  if (
    auto authorized = validateExpectedIdentity(
      request.sourceDatabasePath,
      false,
      request.identityAuthorization.sourceDatabaseIdentity,
      QStringLiteral("authoritative source database"));
    !authorized)
  {
    result.errorMessage = authorized.error();
    return result;
  }
  if (
    auto authorized = validateExpectedIdentity(
      QFileInfo(request.sourceDatabasePath).absolutePath(),
      true,
      request.identityAuthorization.sourceParentIdentity,
      QStringLiteral("source parent directory"));
    !authorized)
  {
    result.errorMessage = authorized.error();
    return result;
  }

  auto sourceIdentity = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
    request.sourceDatabasePath, false);
  if (!sourceIdentity)
  {
    result.errorMessage = sourceIdentity.error();
    return result;
  }

  const QString connection =
    QStringLiteral("helper_checkpoint_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  bool success = false;
  QString operationError;
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    database.setDatabaseName(request.sourceDatabasePath);
    database.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=10000"));
    if (!database.open())
    {
      operationError =
        QStringLiteral("Cannot open the source database for checkpointing: %1")
          .arg(database.lastError().text());
    }
    else if (!dedup::enableAndVerifyForeignKeys(database, &operationError))
    {
      // The helper supplied the actionable foreign-key setup failure.
    }
    else
    {
      QSqlQuery checkpoint(database);
      if (!checkpoint.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"))
          || !checkpoint.next())
      {
        operationError =
          QStringLiteral("Cannot checkpoint the source database: %1")
            .arg(checkpoint.lastError().text());
      }
      else if (checkpoint.value(0).toInt() != 0)
      {
        operationError =
          QStringLiteral("The source database is busy and could not be checkpointed safely.");
      }
      else
      {
        checkpoint.finish();
        QSqlQuery journalMode(database);
        success = journalMode.exec(QStringLiteral("PRAGMA journal_mode=DELETE"))
                  && journalMode.next()
                  && journalMode.value(0).toString().compare(
                       QStringLiteral("delete"), Qt::CaseInsensitive)
                       == 0;
        if (!success)
        {
          operationError =
            journalMode.lastError().isValid()
              ? QStringLiteral("Cannot close the source WAL safely: %1")
                  .arg(journalMode.lastError().text())
              : QStringLiteral("Cannot close the source WAL safely: SQLite refused DELETE journal mode.");
        }
        journalMode.finish();
      }
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connection);
  if (!success)
  {
    result.errorMessage = operationError;
    return result;
  }

  QString cleanupError;
  for (const QString& suffix :
       {QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")})
  {
    const QString sidecarPath = request.sourceDatabasePath + suffix;
    if (
      QFileInfo::exists(sidecarPath)
      && !Service::removeDatabaseAndSidecars(sidecarPath, &cleanupError))
    {
      result.errorMessage = cleanupError.isEmpty()
                              ? QStringLiteral("Cannot remove checkpointed SQLite sidecar '%1'.")
                                  .arg(sidecarPath)
                              : cleanupError;
      return result;
    }
  }

  auto after = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
    request.sourceDatabasePath, false);
  if (!after || !after->sameObject(*sourceIdentity))
  {
    result.errorMessage =
      QStringLiteral("The source database identity changed while checkpointing; relocation was cancelled.");
    return result;
  }
  result.success = true;
  result.stage = QStringLiteral("Source database checkpointed");
  return result;
}

Event estimateFreshDatabaseSize(const dedup::DatabaseRelocationHelperRequest& request)
{
  Event result;
  result.type = EventType::Result;
  result.sourceDatabasePath = request.sourceDatabasePath;
  result.stage = QStringLiteral("Estimating fresh database size");
  if (
    auto budget = enforceRequestedDatabaseBudget(
      request.sourceDatabasePath, request.resourceBudget, QStringLiteral("source database"));
    !budget)
  {
    result.errorMessage = budget.error();
    return result;
  }
  if (
    auto authorized = validateExpectedIdentity(
      request.sourceDatabasePath,
      false,
      request.identityAuthorization.sourceDatabaseIdentity,
      QStringLiteral("authoritative source database"));
    !authorized)
  {
    result.errorMessage = authorized.error();
    return result;
  }
  if (
    auto authorized = validateExpectedIdentity(
      QFileInfo(request.sourceDatabasePath).absolutePath(),
      true,
      request.identityAuthorization.sourceParentIdentity,
      QStringLiteral("source parent directory"));
    !authorized)
  {
    result.errorMessage = authorized.error();
    return result;
  }
  const auto sourceBefore = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
    request.sourceDatabasePath, false);
  if (!sourceBefore)
  {
    result.errorMessage = sourceBefore.error();
    return result;
  }
  result.sourceBytes = QFileInfo(request.sourceDatabasePath).size();
  result.estimatedSnapshotBytes = Service::estimateFreshDatabaseBytes(request.sourceDatabasePath);
  if (result.estimatedSnapshotBytes < 0)
  {
    result.errorMessage = QStringLiteral("The source database could not be inspected for a fresh-size estimate.");
    return result;
  }
  const auto sourceAfter = dedup::DatabaseStorageManifest::capturePhysicalIdentity(
    request.sourceDatabasePath, false);
  if (!sourceAfter || !sourceAfter->sameObject(*sourceBefore))
  {
    result.errorMessage =
      QStringLiteral("The source database identity changed during fresh-size estimation.");
    return result;
  }
  if (result.estimatedSnapshotBytes > request.resourceBudget.maximumDatabaseBytes)
  {
    result.errorMessage = QStringLiteral(
                            "The estimated fresh database exceeds the requested %1-byte relocation budget.")
                            .arg(request.resourceBudget.maximumDatabaseBytes);
    return result;
  }
  result.success = true;
  result.stage = QStringLiteral("Fresh database size estimated");
  return result;
}

int runRequest(const dedup::DatabaseRelocationHelperRequest& request)
{
  if (request.operation == Operation::Checkpoint)
  {
    const Event result = checkpointDatabase(request);
    return writeEvent(result) ? (result.success ? 0 : 3) : 5;
  }
  if (request.operation == Operation::EstimateFreshSize)
  {
    const Event result = estimateFreshDatabaseSize(request);
    return writeEvent(result) ? (result.success ? 0 : 3) : 5;
  }
  if (request.operation == Operation::InspectCandidate)
  {
    const QFileInfo destination(request.destinationDatabasePath);
    Service::CandidateInspection inspection;
    std::optional<Service::ValidationResult> validation;
    const bool compatibilityGuard = request.identityAuthorization.destinationGuardIdentity
      && Service::validateCompatibilityGuard(request.destinationDatabasePath,
           *request.identityAuthorization.destinationGuardIdentity);
    if (destination.exists() && !compatibilityGuard)
    {
      if (
        auto budget = enforceRequestedDatabaseBudget(
          request.destinationDatabasePath,
          request.resourceBudget,
          QStringLiteral("selected candidate database"));
        !budget)
      {
        inspection.errorMessage = budget.error();
      }
      else
      {
        inspection = Service::inspectExistingDestination(request.destinationDatabasePath);
      }
      if (inspection.acceptable)
      {
        if (!request.sourceDatabasePath.isEmpty())
        {
          if (
            auto distinct = validateTargetDoesNotAliasSource(
              request.sourceDatabasePath, request.destinationDatabasePath);
            !distinct)
          {
            inspection.acceptable = false;
            inspection.errorMessage = distinct.error();
          }
        }
        if (inspection.acceptable)
        {
          // Selecting a candidate must not modify it. The expensive SQLite checks still run in this
          // helper, but with the existing-database validator, so a directory chooser can't trigger
          // a checkpoint or journal-mode change in the chosen file.
          validation = Service::validateExistingDatabaseFile(request.destinationDatabasePath);
        }
      }
    }
    else
    {
      Service::InspectRequest inspect;
      inspect.sourceDatabasePath = request.sourceDatabasePath;
      inspect.destinationDirectory = destination.absolutePath();
      inspect.finalFileName = destination.fileName();
      inspect.operatingReserveBytes = request.operatingReserveBytes;
      inspect.estimatedSnapshotBytes = request.estimatedSnapshotBytes;
      if (compatibilityGuard)
        inspect.destinationGuardIdentity = request.identityAuthorization.destinationGuardIdentity;
      if (inspect.estimatedSnapshotBytes < 0)
      {
        // The cheap header check runs before this estimate, so a hostile sparse source can't make
        // the helper open SQLite just to compute the reserve for a fresh database.
        std::expected<Service::DatabaseSizeInfo, QString> size;
        if (!request.sourceDatabasePath.isEmpty())
        {
          size = Service::inspectDatabaseSize(request.sourceDatabasePath);
        }
        if (!size)
        {
          inspection.errorMessage = size.error();
        }
        else
        {
          inspect.estimatedSnapshotBytes =
            Service::estimateFreshDatabaseBytes(request.sourceDatabasePath);
        }
      }
      if (
        inspection.errorMessage.isEmpty()
        && inspect.estimatedSnapshotBytes > request.resourceBudget.maximumDatabaseBytes)
      {
        inspection.errorMessage = QStringLiteral(
                                    "The estimated snapshot exceeds the requested %1-byte "
                                    "relocation budget.")
                                    .arg(request.resourceBudget.maximumDatabaseBytes);
      }
      if (inspection.errorMessage.isEmpty())
      {
        inspection = Service::inspectDestination(inspect);
      }
    }
    Event result = candidateEvent(inspection, validation);
    if (compatibilityGuard) result.candidateExists = false;
    return writeEvent(result) ? (result.success ? 0 : 3) : 5;
  }

  if (request.operation == Operation::Prepare)
  {
    const bool durableIdentityRequest =
      request.identityAuthorization.sourceDatabaseIdentity.has_value()
      || request.identityAuthorization.sourceParentIdentity.has_value()
      || request.identityAuthorization.destinationParentIdentity.has_value();
    if (durableIdentityRequest)
    {
      if (auto authorized = requireSourceAuthorization(request); !authorized)
      {
        Event result;
        result.errorMessage = authorized.error();
        result.stage = QStringLiteral("Authorizing relocation source");
        return writeEvent(result) ? 3 : 5;
      }
    }
    if (durableIdentityRequest && !request.identityAuthorization.destinationParentIdentity.has_value())
    {
      Event result;
      result.errorMessage =
        QStringLiteral("The helper request omitted required destination identity authorization.");
      result.stage = QStringLiteral("Authorizing relocation destination");
      return writeEvent(result) ? 3 : 5;
    }
    if (
      auto authorized = validateExpectedIdentity(
        QFileInfo(request.destinationDatabasePath).absolutePath(),
        true,
        request.identityAuthorization.destinationParentIdentity,
        QStringLiteral("destination parent directory"));
      !authorized)
    {
      Event result;
      result.errorMessage = authorized.error();
      result.stage = QStringLiteral("Authorizing relocation destination");
      return writeEvent(result) ? 3 : 5;
    }
    if (
      auto budget = enforceRequestedDatabaseBudget(
        request.sourceDatabasePath,
        request.resourceBudget,
        QStringLiteral("source database"));
      !budget)
    {
      Event result;
      result.errorMessage = budget.error();
      result.stage = QStringLiteral("Checking relocation limits");
      return writeEvent(result) ? 3 : 5;
    }
    if (request.estimatedSnapshotBytes > request.resourceBudget.maximumDatabaseBytes)
    {
      Event result;
      result.errorMessage = QStringLiteral(
                              "The estimated snapshot exceeds the requested %1-byte relocation "
                              "budget.")
                              .arg(request.resourceBudget.maximumDatabaseBytes);
      result.stage = QStringLiteral("Checking relocation limits");
      return writeEvent(result) ? 3 : 5;
    }
    Service::PrepareRequest prepareRequest;
    prepareRequest.mode = request.mode;
    prepareRequest.temporaryDatabasePath = request.temporaryDatabasePath;
    prepareRequest.destination.sourceDatabasePath = request.sourceDatabasePath;
    prepareRequest.destination.destinationDirectory =
      QFileInfo(request.destinationDatabasePath).absolutePath();
    prepareRequest.destination.finalFileName =
      QFileInfo(request.destinationDatabasePath).fileName();
    prepareRequest.destination.operatingReserveBytes = request.operatingReserveBytes;
    prepareRequest.destination.estimatedSnapshotBytes = request.estimatedSnapshotBytes;
    prepareRequest.destination.destinationGuardIdentity = request.identityAuthorization.destinationGuardIdentity;
    prepareRequest.progressCallback = [](const qint64 completed, const qint64 total, const QString& stage) {
      Event progress;
      progress.type = EventType::Progress;
      progress.completedBytes = completed;
      progress.totalBytes = total;
      progress.stage = stage;
      static_cast<void>(writeEvent(progress));
    };
    const Service::PreparedRelocation prepared = Service::prepare(prepareRequest);
    Event result;
    result.type = EventType::Result;
    result.success = prepared.prepared;
    result.cancelled = prepared.cancelled;
    result.completedBytes = prepared.destinationBytes;
    result.totalBytes = prepared.sourceBytes;
    result.stage = prepared.prepared ? QStringLiteral("Prepared database validated")
                                     : QStringLiteral("Preparing database failed");
    result.errorMessage = prepared.errorMessage;
    result.temporaryDatabasePath = prepared.temporaryDatabasePath;
    result.destinationDatabasePath = prepared.destinationDatabasePath;
    result.schemaVersion = prepared.validation.schemaVersion;
    result.rowCounts = prepared.validation.rowCounts;
    return writeEvent(result) ? (result.success ? 0 : (result.cancelled ? 4 : 3)) : 5;
  }

  if (request.operation == Operation::ValidateExisting)
  {
    if (!QFileInfo::exists(request.destinationDatabasePath))
    {
      Event result;
      result.errorMessage = QStringLiteral("The selected existing database is missing.");
      result.stage = QStringLiteral("Validating helper paths");
      return writeEvent(result) ? 3 : 5;
    }
    if (
      auto budget = enforceRequestedDatabaseBudget(
        request.destinationDatabasePath,
        request.resourceBudget,
        QStringLiteral("selected existing database"));
      !budget)
    {
      Event result;
      result.errorMessage = budget.error();
      result.stage = QStringLiteral("Checking relocation limits");
      return writeEvent(result) ? 3 : 5;
    }
    const auto policy = Service::inspectExistingDestination(request.destinationDatabasePath);
    if (!policy.acceptable)
    {
      Event result;
      result.errorMessage = policy.errorMessage;
      result.stage = QStringLiteral("Validating existing database location");
      return writeEvent(result) ? 3 : 5;
    }
    if (
      auto authorized = validateExpectedIdentity(
        request.destinationDatabasePath,
        false,
        request.identityAuthorization.destinationDatabaseIdentity,
        QStringLiteral("selected destination database"));
      !authorized)
    {
      Event result;
      result.errorMessage = authorized.error();
      result.stage = QStringLiteral("Validating helper paths");
      return writeEvent(result) ? 3 : 5;
    }
    if (
      auto authorized = validateExpectedIdentity(
        QFileInfo(request.destinationDatabasePath).absolutePath(),
        true,
        request.identityAuthorization.destinationParentIdentity,
        QStringLiteral("destination parent directory"));
      !authorized)
    {
      Event result;
      result.errorMessage = authorized.error();
      result.stage = QStringLiteral("Validating helper paths");
      return writeEvent(result) ? 3 : 5;
    }
    if (
      auto authorized = validateExpectedIdentity(
        request.sourceDatabasePath,
        false,
        request.identityAuthorization.sourceDatabaseIdentity,
        QStringLiteral("authoritative source database"));
      !authorized)
    {
      Event result;
      result.errorMessage = authorized.error();
      result.stage = QStringLiteral("Validating helper paths");
      return writeEvent(result) ? 3 : 5;
    }
    if (!request.sourceDatabasePath.isEmpty())
    {
      if (
        auto distinct = validateTargetDoesNotAliasSource(
          request.sourceDatabasePath, request.destinationDatabasePath);
        !distinct)
      {
        Event result;
        result.errorMessage = distinct.error();
        result.stage = QStringLiteral("Validating helper paths");
        return writeEvent(result) ? 3 : 5;
      }
    }
    Service::ValidationResult validation =
      Service::validateExistingDatabaseFile(request.destinationDatabasePath);
    Event result = validationEvent(validation);
    result.candidateExists = true;
    result.candidateAcceptable = policy.acceptable;
    result.sourceDatabasePath = request.sourceDatabasePath;
    result.destinationDirectory = policy.destinationDirectory;
    result.fileSystem = policy.fileSystem;
    result.sourceBytes = policy.sourceBytes;
    result.requiredBytes = policy.requiredBytes;
    result.availableBytes = policy.availableBytes;
    result.warningMessage = policy.warningMessage;
    result.destinationDatabasePath = request.destinationDatabasePath;
    return writeEvent(result) ? (result.success ? 0 : 3) : 5;
  }

  if (
    !QFileInfo::exists(request.sourceDatabasePath)
    || !QFileInfo::exists(request.temporaryDatabasePath))
  {
    Event result;
    result.errorMessage = QStringLiteral("The source or validation target is missing.");
    result.stage = QStringLiteral("Validating helper paths");
    return writeEvent(result) ? 3 : 5;
  }
  if (
    auto distinct = validateTargetDoesNotAliasSource(
      request.sourceDatabasePath, request.temporaryDatabasePath);
    !distinct)
  {
    Event result;
    result.errorMessage = distinct.error();
    result.stage = QStringLiteral("Validating helper paths");
    return writeEvent(result) ? 3 : 5;
  }

  if (request.operation == Operation::ValidatePrepared)
  {
    const bool manifestBoundValidation =
      request.identityAuthorization.sourceDatabaseIdentity.has_value()
      || request.identityAuthorization.sourceParentIdentity.has_value()
      || request.identityAuthorization.destinationParentIdentity.has_value()
      || request.identityAuthorization.temporaryDatabaseIdentity.has_value();
    if (
      manifestBoundValidation
      && (!request.identityAuthorization.sourceDatabaseIdentity.has_value()
          || !request.identityAuthorization.sourceParentIdentity.has_value()
          || !request.identityAuthorization.destinationParentIdentity.has_value()
          || !request.identityAuthorization.temporaryDatabaseIdentity.has_value()))
    {
      Event result;
      result.errorMessage = QStringLiteral(
        "Prepared validation requires source, parent, destination-parent, and temporary "
        "physical identities.");
      result.stage = QStringLiteral("Authorizing prepared database");
      return writeEvent(result) ? 3 : 5;
    }
    if (manifestBoundValidation)
    {
      if (auto authorized = requireSourceAuthorization(request); !authorized)
      {
        Event result;
        result.errorMessage = authorized.error();
        result.stage = QStringLiteral("Authorizing prepared database");
        return writeEvent(result) ? 3 : 5;
      }
      for (const auto& [path, directory, expected, role] : std::array{
           std::tuple{request.temporaryDatabasePath,
                      false,
                      request.identityAuthorization.temporaryDatabaseIdentity,
                      QStringLiteral("prepared database")},
           std::tuple{QFileInfo(request.destinationDatabasePath).absolutePath(),
                      true,
                      request.identityAuthorization.destinationParentIdentity,
                      QStringLiteral("destination parent directory")}})
      {
        if (auto authorized = validateExpectedIdentity(path, directory, expected, role); !authorized)
        {
          Event result;
          result.errorMessage = authorized.error();
          result.stage = QStringLiteral("Authorizing prepared database");
          return writeEvent(result) ? 3 : 5;
        }
      }
    }
    if (
      auto budget = enforceRequestedDatabaseBudget(
        request.temporaryDatabasePath,
        request.resourceBudget,
        QStringLiteral("prepared database"));
      !budget)
    {
      Event result;
      result.errorMessage = budget.error();
      result.stage = QStringLiteral("Checking relocation limits");
      return writeEvent(result) ? 3 : 5;
    }
    Service::ValidationResult validation = Service::validateDatabaseFile(
      request.temporaryDatabasePath,
      request.mode == Service::PrepareMode::ExistingDatabaseSnapshot
        ? Service::ValidationPolicy::SupportedInitializedExisting
        : Service::ValidationPolicy::CurrentSchema);
    Event result = validationEvent(validation);
    result.temporaryDatabasePath = request.temporaryDatabasePath;
    result.destinationDatabasePath = request.destinationDatabasePath;
    return writeEvent(result) ? (result.success ? 0 : 3) : 5;
  }

  auto prepared = reconstructPrepared(request);
  if (!prepared)
  {
    Event result;
    result.errorMessage = prepared.error();
    result.stage = QStringLiteral("Reauthorizing prepared database");
    return writeEvent(result) ? 3 : 5;
  }
  if (
    auto budget = enforceRequestedDatabaseBudget(
      request.temporaryDatabasePath,
      request.resourceBudget,
      QStringLiteral("prepared database"));
    !budget)
  {
    Event result;
    result.errorMessage = budget.error();
    result.stage = QStringLiteral("Checking relocation limits");
    return writeEvent(result) ? 3 : 5;
  }
  Service::PublishResult published = Service::publish(&*prepared);
  Event result;
  result.success = published.published;
  result.stage = published.published ? QStringLiteral("Destination published")
                                     : QStringLiteral("Publishing destination failed");
  result.errorMessage = published.errorMessage;
  result.destinationDatabasePath = published.destinationDatabasePath;
  result.schemaVersion = published.validation.schemaVersion;
  result.rowCounts = published.validation.rowCounts;
  return writeEvent(result) ? (result.success ? 0 : 3) : 5;
}

}  // namespace

int main(int argc, char* argv[])
{
  QCoreApplication application(argc, argv);
  if (
    application.arguments().size() != 2
    || application.arguments().at(1) != QStringLiteral("--stdio-single-operation"))
  {
    return 2;
  }
  if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1)
  {
    return 6;
  }
  const QByteArray requestBytes = readBoundedRequest();
  auto request = dedup::decodeDatabaseRelocationHelperRequest(requestBytes);
  if (!request)
  {
    Event result;
    result.errorMessage = request.error();
    result.stage = QStringLiteral("Reading helper request");
    return writeEvent(result) ? 2 : 5;
  }
  return runRequest(*request);
}
