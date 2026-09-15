#include "DatabaseRelocationHelperProtocol.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <limits>

namespace dedup {
namespace {

using Operation = DatabaseRelocationHelperOperation;
using PrepareMode = DatabaseRelocationService::PrepareMode;
using EventType = DatabaseRelocationHelperEventType;

QString operationName(const Operation operation)
{
  switch (operation)
  {
    case Operation::Prepare:
      return QStringLiteral("prepare");
    case Operation::ValidatePrepared:
      return QStringLiteral("validate-prepared");
    case Operation::ValidateExisting:
      return QStringLiteral("validate-existing");
    case Operation::Publish:
      return QStringLiteral("publish");
    case Operation::InspectCandidate:
      return QStringLiteral("inspect-candidate");
    case Operation::Checkpoint:
      return QStringLiteral("checkpoint");
    case Operation::EstimateFreshSize:
      return QStringLiteral("estimate-fresh-size");
  }
  return {};
}

std::expected<Operation, QString> parseOperation(const QString& value)
{
  if (value == QStringLiteral("prepare"))
  {
    return Operation::Prepare;
  }
  if (value == QStringLiteral("validate-prepared"))
  {
    return Operation::ValidatePrepared;
  }
  if (value == QStringLiteral("validate-existing"))
  {
    return Operation::ValidateExisting;
  }
  if (value == QStringLiteral("publish"))
  {
    return Operation::Publish;
  }
  if (value == QStringLiteral("inspect-candidate")
      || value == QStringLiteral("validate-candidate"))
  {
    return Operation::InspectCandidate;
  }
  if (value == QStringLiteral("checkpoint"))
  {
    return Operation::Checkpoint;
  }
  if (value == QStringLiteral("estimate-fresh-size"))
  {
    return Operation::EstimateFreshSize;
  }
  return std::unexpected(QStringLiteral("Unsupported relocation helper operation."));
}

QString modeName(const PrepareMode mode)
{
  switch (mode)
  {
    case PrepareMode::ExistingDatabaseSnapshot:
      return QStringLiteral("snapshot");
    case PrepareMode::FreshPreservingTrash:
      return QStringLiteral("fresh");
  }
  return {};
}

std::expected<PrepareMode, QString> parseMode(const QString& value)
{
  if (value == QStringLiteral("snapshot"))
  {
    return PrepareMode::ExistingDatabaseSnapshot;
  }
  if (value == QStringLiteral("fresh"))
  {
    return PrepareMode::FreshPreservingTrash;
  }
  return std::unexpected(QStringLiteral("Unsupported relocation preparation mode."));
}

QString eventTypeName(const EventType type)
{
  switch (type)
  {
    case EventType::Progress:
      return QStringLiteral("progress");
    case EventType::Result:
      return QStringLiteral("result");
  }
  return {};
}

std::expected<EventType, QString> parseEventType(const QString& value)
{
  if (value == QStringLiteral("progress"))
  {
    return EventType::Progress;
  }
  if (value == QStringLiteral("result"))
  {
    return EventType::Result;
  }
  return std::unexpected(QStringLiteral("Unsupported relocation helper event type."));
}

QString encodeInteger(const qint64 value)
{
  return QString::number(value);
}

std::expected<qint64, QString>
  parseInteger(const QJsonObject& object, const QString& field, const bool required)
{
  const auto iterator = object.constFind(field);
  if (iterator == object.constEnd())
  {
    if (!required)
    {
      return 0;
    }
    return std::unexpected(QStringLiteral("Missing integer field '%1'.").arg(field));
  }
  if (!iterator->isString())
  {
    return std::unexpected(QStringLiteral("Field '%1' must be a decimal string.").arg(field));
  }
  bool ok = false;
  const qint64 value = iterator->toString().toLongLong(&ok, 10);
  if (!ok)
  {
    return std::unexpected(QStringLiteral("Field '%1' is not a valid integer.").arg(field));
  }
  return value;
}

std::expected<QString, QString>
  parseString(const QJsonObject& object, const QString& field, const bool allowEmpty)
{
  const auto iterator = object.constFind(field);
  if (iterator == object.constEnd() || !iterator->isString())
  {
    return std::unexpected(QStringLiteral("Missing or invalid string field '%1'.").arg(field));
  }
  const QString value = iterator->toString();
  if (!allowEmpty && value.isEmpty())
  {
    return std::unexpected(QStringLiteral("Field '%1' must not be empty.").arg(field));
  }
  return value;
}

std::expected<QJsonObject, QString> parseObject(const QByteArray& bytes, const qsizetype maximum)
{
  if (bytes.isEmpty() || bytes.size() > maximum || bytes.contains('\0'))
  {
    return std::unexpected(QStringLiteral("The relocation helper frame is empty or oversized."));
  }
  QJsonParseError error;
  const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
  if (error.error != QJsonParseError::NoError || !document.isObject())
  {
    return std::unexpected(QStringLiteral("The relocation helper frame is not valid JSON."));
  }
  return document.object();
}

std::expected<void, QString>
  rejectUnknownFields(const QJsonObject& object, const QSet<QString>& allowed)
{
  for (auto iterator = object.constBegin(); iterator != object.constEnd(); ++iterator)
  {
    if (!allowed.contains(iterator.key()))
    {
      return std::unexpected(
        QStringLiteral("Unexpected relocation helper field '%1'.").arg(iterator.key()));
    }
  }
  return {};
}

QJsonObject encodeResourceBudget(const DatabaseRelocationHelperResourceBudget& budget)
{
  return {
    {QStringLiteral("maximumDatabaseBytes"), encodeInteger(budget.maximumDatabaseBytes)},
    {QStringLiteral("maximumDatabasePages"), encodeInteger(budget.maximumDatabasePages)},
    {QStringLiteral("validationWallTimeMs"), encodeInteger(budget.validationWallTimeMs)},
    {QStringLiteral("validationCpuTimeMs"), encodeInteger(budget.validationCpuTimeMs)},
    {QStringLiteral("helperMemoryBytes"), encodeInteger(budget.helperMemoryBytes)},
    {QStringLiteral("cpuHardCapPercent"), encodeInteger(budget.cpuHardCapPercent)},
    {QStringLiteral("processLimit"), encodeInteger(budget.processLimit)},
    {QStringLiteral("copyDeadlineCapMs"), encodeInteger(budget.copyDeadlineCapMs)},
    {QStringLiteral("startTimeoutMs"), encodeInteger(budget.startTimeoutMs)},
    {QStringLiteral("cancellationGraceMs"), encodeInteger(budget.cancellationGraceMs)},
  };
}

std::expected<DatabaseRelocationHelperResourceBudget, QString>
  decodeResourceBudget(const QJsonObject& request)
{
  const auto value = request.value(QStringLiteral("resourceBudget"));
  if (!value.isObject())
  {
    return std::unexpected(QStringLiteral("Missing or invalid relocation resource budget."));
  }
  const QJsonObject object = value.toObject();
  const auto fields = rejectUnknownFields(
    object,
    {QStringLiteral("maximumDatabaseBytes"),
     QStringLiteral("maximumDatabasePages"),
     QStringLiteral("validationWallTimeMs"),
     QStringLiteral("validationCpuTimeMs"),
     QStringLiteral("helperMemoryBytes"),
     QStringLiteral("cpuHardCapPercent"),
     QStringLiteral("processLimit"),
     QStringLiteral("copyDeadlineCapMs"),
     QStringLiteral("startTimeoutMs"),
     QStringLiteral("cancellationGraceMs")});
  if (!fields)
  {
    return std::unexpected(fields.error());
  }
  auto maximumBytes = parseInteger(object, QStringLiteral("maximumDatabaseBytes"), true);
  auto maximumPages = parseInteger(object, QStringLiteral("maximumDatabasePages"), true);
  auto wallTime = parseInteger(object, QStringLiteral("validationWallTimeMs"), true);
  auto cpuTime = parseInteger(object, QStringLiteral("validationCpuTimeMs"), true);
  auto memory = parseInteger(object, QStringLiteral("helperMemoryBytes"), true);
  auto cpuRate = parseInteger(object, QStringLiteral("cpuHardCapPercent"), true);
  auto processLimit = parseInteger(object, QStringLiteral("processLimit"), true);
  auto copyCap = parseInteger(object, QStringLiteral("copyDeadlineCapMs"), true);
  auto start = parseInteger(object, QStringLiteral("startTimeoutMs"), true);
  auto grace = parseInteger(object, QStringLiteral("cancellationGraceMs"), true);
  if (!maximumBytes || !maximumPages || !wallTime || !cpuTime || !memory || !cpuRate
      || !processLimit || !copyCap || !start || !grace)
  {
    return std::unexpected(QStringLiteral("The relocation resource budget is incomplete."));
  }
  constexpr qint64 kMinimumCopyBudgetMs = 5LL * 60LL * 1000LL;
  constexpr qint64 kMinimumHelperMemoryBytes = 64LL * 1024LL * 1024LL;
  if (
    *maximumBytes <= 0 || *maximumBytes > kDatabaseRelocationHelperMaxDatabaseBytes
    || *maximumPages <= 0 || *maximumPages > kDatabaseRelocationHelperMaxDatabasePages
    || *wallTime < 1000 || *wallTime > kDatabaseRelocationHelperValidationWallTimeoutMs
    || *cpuTime < 1000 || *cpuTime > kDatabaseRelocationHelperValidationCpuTimeoutMs
    || *memory < kMinimumHelperMemoryBytes
    || *memory > kDatabaseRelocationHelperProcessMemoryBytes || *cpuRate < 1
    || *cpuRate > kDatabaseRelocationHelperCpuRatePercent || *processLimit != 1
    || *copyCap < kMinimumCopyBudgetMs
    || *copyCap > kDatabaseRelocationHelperCopyDeadlineCapMs || *start < 100
    || *start > kDatabaseRelocationHelperStartTimeoutMs || *grace < 0
    || *grace > kDatabaseRelocationHelperCancellationGraceMs)
  {
    return std::unexpected(
      QStringLiteral("The relocation resource budget exceeds the supported hard limits."));
  }
  return DatabaseRelocationHelperResourceBudget{
    *maximumBytes,
    *maximumPages,
    *wallTime,
    *cpuTime,
    *memory,
    *cpuRate,
    *processLimit,
    *copyCap,
    *start,
    *grace};
}

QJsonObject encodePhysicalIdentity(const DatabaseStoragePhysicalIdentity& identity)
{
  return {
    {QStringLiteral("volumeSerial"),
     QString::number(identity.volumeSerial, 16).rightJustified(16, QLatin1Char('0'))},
    {QStringLiteral("fileId"), QString::fromLatin1(identity.fileId.toHex())},
    {QStringLiteral("attributes"), static_cast<qint64>(identity.attributes)},
    {QStringLiteral("reparseTag"), static_cast<qint64>(identity.reparseTag)},
    {QStringLiteral("directory"), identity.directory},
  };
}

std::expected<DatabaseStoragePhysicalIdentity, QString>
  decodePhysicalIdentity(const QJsonValue& value, const QString& role)
{
  if (!value.isObject())
  {
    return std::unexpected(QStringLiteral("The helper identity '%1' is not an object.").arg(role));
  }
  const QJsonObject object = value.toObject();
  const auto fields = rejectUnknownFields(
    object,
    {QStringLiteral("volumeSerial"),
     QStringLiteral("fileId"),
     QStringLiteral("attributes"),
     QStringLiteral("reparseTag"),
     QStringLiteral("directory")});
  if (!fields)
  {
    return std::unexpected(fields.error());
  }
  const QJsonValue volumeValue = object.value(QStringLiteral("volumeSerial"));
  const QJsonValue fileIdValue = object.value(QStringLiteral("fileId"));
  const QJsonValue attributesValue = object.value(QStringLiteral("attributes"));
  const QJsonValue reparseTagValue = object.value(QStringLiteral("reparseTag"));
  const QJsonValue directoryValue = object.value(QStringLiteral("directory"));
  if (
    !volumeValue.isString() || !fileIdValue.isString() || !attributesValue.isDouble()
    || !reparseTagValue.isDouble() || !directoryValue.isBool())
  {
    return std::unexpected(QStringLiteral("The helper identity '%1' has invalid fields.").arg(role));
  }
  bool volumeOk = false;
  const quint64 volumeSerial = volumeValue.toString().toULongLong(&volumeOk, 16);
  const QByteArray fileId = QByteArray::fromHex(fileIdValue.toString().toLatin1());
  const qint64 attributes = attributesValue.toInteger(-1);
  const qint64 reparseTag = reparseTagValue.toInteger(-1);
  if (
    !volumeOk || fileId.size() != 16
    || attributes < 0 || attributes > std::numeric_limits<quint32>::max()
    || reparseTag < 0 || reparseTag > std::numeric_limits<quint32>::max())
  {
    return std::unexpected(QStringLiteral("The helper identity '%1' is invalid.").arg(role));
  }
  DatabaseStoragePhysicalIdentity identity;
  identity.volumeSerial = volumeSerial;
  identity.fileId = fileId;
  identity.attributes = static_cast<quint32>(attributes);
  identity.reparseTag = static_cast<quint32>(reparseTag);
  identity.directory = directoryValue.toBool();
  if (
    (identity.attributes & 0x00000400U) != 0U
    || identity.reparseTag != 0U)
  {
    return std::unexpected(QStringLiteral("The helper identity '%1' is not usable.").arg(role));
  }
  return identity;
}

QJsonObject encodeIdentityAuthorization(
  const DatabaseRelocationHelperIdentityAuthorization& authorization)
{
  QJsonObject object;
  if (authorization.sourceDatabaseIdentity.has_value())
  {
    object.insert(
      QStringLiteral("sourceDatabaseIdentity"), encodePhysicalIdentity(*authorization.sourceDatabaseIdentity));
  }
  if (authorization.sourceParentIdentity.has_value())
  {
    object.insert(
      QStringLiteral("sourceParentIdentity"), encodePhysicalIdentity(*authorization.sourceParentIdentity));
  }
  if (authorization.destinationParentIdentity.has_value())
  {
    object.insert(
      QStringLiteral("destinationParentIdentity"),
      encodePhysicalIdentity(*authorization.destinationParentIdentity));
  }
  if (authorization.temporaryDatabaseIdentity.has_value())
  {
    object.insert(
      QStringLiteral("temporaryDatabaseIdentity"),
      encodePhysicalIdentity(*authorization.temporaryDatabaseIdentity));
  }
  if (authorization.destinationDatabaseIdentity.has_value())
  {
    object.insert(
      QStringLiteral("destinationDatabaseIdentity"),
      encodePhysicalIdentity(*authorization.destinationDatabaseIdentity));
  }
  if (authorization.destinationGuardIdentity)
    object.insert(QStringLiteral("destinationGuardIdentity"),
      encodePhysicalIdentity(*authorization.destinationGuardIdentity));
  return object;
}

std::expected<DatabaseRelocationHelperIdentityAuthorization, QString>
  decodeIdentityAuthorization(const QJsonObject& request)
{
  const QJsonValue value = request.value(QStringLiteral("identityAuthorization"));
  if (value.isUndefined() || value.isNull())
  {
    return DatabaseRelocationHelperIdentityAuthorization{};
  }
  if (!value.isObject())
  {
    return std::unexpected(QStringLiteral("The helper identity authorization is invalid."));
  }
  const QJsonObject object = value.toObject();
  const auto fields = rejectUnknownFields(
    object,
    {QStringLiteral("sourceDatabaseIdentity"),
     QStringLiteral("sourceParentIdentity"),
     QStringLiteral("destinationParentIdentity"),
     QStringLiteral("temporaryDatabaseIdentity"),
     QStringLiteral("destinationDatabaseIdentity"),
     QStringLiteral("destinationGuardIdentity")});
  if (!fields)
  {
    return std::unexpected(fields.error());
  }
  DatabaseRelocationHelperIdentityAuthorization authorization;
  const auto decodeOptional = [&](
    const QString& name,
    std::optional<DatabaseStoragePhysicalIdentity>* output) -> std::expected<void, QString> {
    const QJsonValue identityValue = object.value(name);
    if (identityValue.isUndefined() || identityValue.isNull())
    {
      return {};
    }
    auto identity = decodePhysicalIdentity(identityValue, name);
    if (!identity)
    {
      return std::unexpected(identity.error());
    }
    *output = std::move(*identity);
    return {};
  };
  if (auto decoded = decodeOptional(
        QStringLiteral("sourceDatabaseIdentity"), &authorization.sourceDatabaseIdentity);
      !decoded)
  {
    return std::unexpected(decoded.error());
  }
  if (auto decoded = decodeOptional(
        QStringLiteral("sourceParentIdentity"), &authorization.sourceParentIdentity);
      !decoded)
  {
    return std::unexpected(decoded.error());
  }
  if (auto decoded = decodeOptional(
        QStringLiteral("destinationParentIdentity"), &authorization.destinationParentIdentity);
      !decoded)
  {
    return std::unexpected(decoded.error());
  }
  if (auto decoded = decodeOptional(
        QStringLiteral("temporaryDatabaseIdentity"), &authorization.temporaryDatabaseIdentity);
      !decoded)
  {
    return std::unexpected(decoded.error());
  }
  if (auto decoded = decodeOptional(
        QStringLiteral("destinationDatabaseIdentity"), &authorization.destinationDatabaseIdentity);
      !decoded)
  {
    return std::unexpected(decoded.error());
  }
  if (auto decoded = decodeOptional(
        QStringLiteral("destinationGuardIdentity"), &authorization.destinationGuardIdentity); !decoded)
    return std::unexpected(decoded.error());
  return authorization;
}

bool pathsEqual(const QString& left, const QString& right)
{
  const QString normalizedLeft = QDir::cleanPath(QFileInfo(left).absoluteFilePath());
  const QString normalizedRight = QDir::cleanPath(QFileInfo(right).absoluteFilePath());
#ifdef Q_OS_WIN
  return normalizedLeft.compare(normalizedRight, Qt::CaseInsensitive) == 0;
#else
  return normalizedLeft == normalizedRight;
#endif
}

std::expected<QString, QString> validatedAbsolutePath(const QString& path, const QString& role)
{
  const QFileInfo info(path);
  if (path.isEmpty() || !info.isAbsolute())
  {
    return std::unexpected(QStringLiteral("The %1 path must be absolute.").arg(role));
  }
  return QDir::cleanPath(info.absoluteFilePath());
}

std::expected<void, QString> validateRequestPaths(DatabaseRelocationHelperRequest* request)
{
  if (request == nullptr)
  {
    return std::unexpected(QStringLiteral("No relocation helper request was supplied."));
  }
  const bool sourceOptional =
    request->operation == Operation::ValidateExisting
    || request->operation == Operation::InspectCandidate;
  const bool sourceOnly = request->operation == Operation::Checkpoint
                          || request->operation == Operation::EstimateFreshSize;
  auto source = request->sourceDatabasePath.isEmpty()
                  ? std::expected<QString, QString>{QString()}
                  : validatedAbsolutePath(request->sourceDatabasePath, QStringLiteral("source"));
  std::expected<QString, QString> destination = QString();
  if (!sourceOnly)
  {
    destination =
      validatedAbsolutePath(request->destinationDatabasePath, QStringLiteral("destination database"));
  }
  if (!source || (!sourceOptional && source->isEmpty()))
  {
    return std::unexpected(
      source ? QStringLiteral("The source path must not be empty.") : source.error());
  }
  if (!destination)
  {
    return std::unexpected(destination.error());
  }
  request->sourceDatabasePath = *source;
  request->destinationDatabasePath = *destination;

  if (sourceOnly)
  {
    if (request->sourceDatabasePath.isEmpty())
    {
      return std::unexpected(QStringLiteral("The source path must not be empty."));
    }
    if (!request->temporaryDatabasePath.isEmpty())
    {
      return std::unexpected(
        QStringLiteral("Source-only helper operations must not name a temporary artifact."));
    }
  }

  if (!request->sourceDatabasePath.isEmpty()
      && pathsEqual(request->sourceDatabasePath, request->destinationDatabasePath))
  {
    return std::unexpected(
      QStringLiteral("Source and destination database paths must be distinct."));
  }
  if (
    request->operation == Operation::ValidateExisting
    || request->operation == Operation::InspectCandidate)
  {
    if (!request->temporaryDatabasePath.isEmpty())
    {
      return std::unexpected(
        QStringLiteral("Existing-database validation must not name a temporary artifact."));
    }
  }
  else if (!sourceOnly)
  {
    auto temporary =
      validatedAbsolutePath(request->temporaryDatabasePath, QStringLiteral("temporary database"));
    if (!temporary)
    {
      return std::unexpected(temporary.error());
    }
    request->temporaryDatabasePath = *temporary;
    if (
      pathsEqual(request->sourceDatabasePath, request->temporaryDatabasePath)
      || pathsEqual(request->temporaryDatabasePath, request->destinationDatabasePath))
    {
      return std::unexpected(
        QStringLiteral("Source, temporary, and destination database paths must be distinct."));
    }
    if (
      !pathsEqual(
        QFileInfo(request->temporaryDatabasePath).absolutePath(),
        QFileInfo(request->destinationDatabasePath).absolutePath()))
    {
      return std::unexpected(
        QStringLiteral("The temporary database must be a sibling of the destination database."));
    }
    static const QRegularExpression ownedTemporaryPattern(QStringLiteral(
      R"(\.relocation-[A-Za-z0-9_-]{1,128}\.tmp$)"));
    if (
      !ownedTemporaryPattern.match(QFileInfo(request->temporaryDatabasePath).fileName()).hasMatch())
    {
      return std::unexpected(
        QStringLiteral("The temporary database path is not an owned relocation artifact."));
    }
  }
  if (
    request->operatingReserveBytes < 0 || request->estimatedSnapshotBytes < -1)
  {
    return std::unexpected(QStringLiteral("Relocation byte limits are invalid."));
  }
  return {};
}

QByteArray compactObject(const QJsonObject& object)
{
  return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

}  // namespace

std::expected<QByteArray, QString>
  encodeDatabaseRelocationHelperRequest(const DatabaseRelocationHelperRequest& request)
{
  DatabaseRelocationHelperRequest normalized = request;
  if (auto valid = validateRequestPaths(&normalized); !valid)
  {
    return std::unexpected(valid.error());
  }
  const QJsonObject budgetContainer{
    {QStringLiteral("resourceBudget"), encodeResourceBudget(normalized.resourceBudget)}};
  if (const auto budget = decodeResourceBudget(budgetContainer); !budget)
  {
    return std::unexpected(budget.error());
  }
  QJsonObject object{
    {QStringLiteral("version"), kDatabaseRelocationHelperProtocolVersion},
    {QStringLiteral("operation"), operationName(normalized.operation)},
    {QStringLiteral("mode"), modeName(normalized.mode)},
    {QStringLiteral("sourceDatabasePath"), normalized.sourceDatabasePath},
    {QStringLiteral("temporaryDatabasePath"), normalized.temporaryDatabasePath},
    {QStringLiteral("destinationDatabasePath"), normalized.destinationDatabasePath},
    {QStringLiteral("operatingReserveBytes"), encodeInteger(normalized.operatingReserveBytes)},
    {QStringLiteral("estimatedSnapshotBytes"), encodeInteger(normalized.estimatedSnapshotBytes)},
    {QStringLiteral("resourceBudget"), encodeResourceBudget(normalized.resourceBudget)},
    {QStringLiteral("identityAuthorization"),
     encodeIdentityAuthorization(normalized.identityAuthorization)},
  };
  QByteArray encoded = compactObject(object);
  if (encoded.size() > kDatabaseRelocationHelperMaxRequestBytes)
  {
    return std::unexpected(QStringLiteral("The relocation helper request is oversized."));
  }
  return encoded;
}

std::expected<DatabaseRelocationHelperRequest, QString>
  decodeDatabaseRelocationHelperRequest(const QByteArray& json)
{
  auto parsed = parseObject(json, kDatabaseRelocationHelperMaxRequestBytes);
  if (!parsed)
  {
    return std::unexpected(parsed.error());
  }
  const auto fields = rejectUnknownFields(
    *parsed,
    {QStringLiteral("version"),
     QStringLiteral("operation"),
     QStringLiteral("mode"),
     QStringLiteral("sourceDatabasePath"),
     QStringLiteral("temporaryDatabasePath"),
     QStringLiteral("destinationDatabasePath"),
     QStringLiteral("operatingReserveBytes"),
     QStringLiteral("estimatedSnapshotBytes"),
     QStringLiteral("resourceBudget"),
     QStringLiteral("identityAuthorization")});
  if (!fields)
  {
    return std::unexpected(fields.error());
  }
  const auto version = parsed->value(QStringLiteral("version"));
  if (
    !version.isDouble()
    || version.toInt(std::numeric_limits<int>::min())
         != kDatabaseRelocationHelperProtocolVersion)
  {
    return std::unexpected(QStringLiteral("Unsupported relocation helper protocol version."));
  }
  auto operation = parseString(*parsed, QStringLiteral("operation"), false)
                     .and_then(parseOperation);
  auto mode = parseString(*parsed, QStringLiteral("mode"), false).and_then(parseMode);
  auto source = parseString(
    *parsed,
    QStringLiteral("sourceDatabasePath"),
    operation
      && (*operation == Operation::ValidateExisting || *operation == Operation::InspectCandidate));
  auto temporary = parseString(
    *parsed,
    QStringLiteral("temporaryDatabasePath"),
    operation
      && (*operation == Operation::ValidateExisting || *operation == Operation::InspectCandidate
          || *operation == Operation::Checkpoint || *operation == Operation::EstimateFreshSize));
  auto destination = parseString(
    *parsed,
    QStringLiteral("destinationDatabasePath"),
    operation
      && (*operation == Operation::Checkpoint || *operation == Operation::EstimateFreshSize));
  auto reserve = parseInteger(*parsed, QStringLiteral("operatingReserveBytes"), true);
  auto estimated = parseInteger(*parsed, QStringLiteral("estimatedSnapshotBytes"), true);
  auto resourceBudget = decodeResourceBudget(*parsed);
  auto identityAuthorization = decodeIdentityAuthorization(*parsed);
  if (!operation)
  {
    return std::unexpected(operation.error());
  }
  if (!mode)
  {
    return std::unexpected(mode.error());
  }
  if (!source)
  {
    return std::unexpected(source.error());
  }
  if (!temporary)
  {
    return std::unexpected(temporary.error());
  }
  if (!destination)
  {
    return std::unexpected(destination.error());
  }
  if (!reserve)
  {
    return std::unexpected(reserve.error());
  }
  if (!estimated)
  {
    return std::unexpected(estimated.error());
  }
  if (!resourceBudget)
  {
    return std::unexpected(resourceBudget.error());
  }
  if (!identityAuthorization)
  {
    return std::unexpected(identityAuthorization.error());
  }
  DatabaseRelocationHelperRequest request;
  request.operation = *operation;
  request.mode = *mode;
  request.sourceDatabasePath = *source;
  request.temporaryDatabasePath = *temporary;
  request.destinationDatabasePath = *destination;
  request.operatingReserveBytes = *reserve;
  request.estimatedSnapshotBytes = *estimated;
  request.resourceBudget = *resourceBudget;
  request.identityAuthorization = std::move(*identityAuthorization);
  if (auto valid = validateRequestPaths(&request); !valid)
  {
    return std::unexpected(valid.error());
  }
  return request;
}

std::expected<QByteArray, QString>
  encodeDatabaseRelocationHelperEvent(const DatabaseRelocationHelperEvent& event)
{
  QJsonObject rowCounts;
  for (auto iterator = event.rowCounts.constBegin(); iterator != event.rowCounts.constEnd(); ++iterator)
  {
    rowCounts.insert(iterator.key(), encodeInteger(iterator.value()));
  }
  QJsonObject object{
    {QStringLiteral("version"), kDatabaseRelocationHelperProtocolVersion},
    {QStringLiteral("type"), eventTypeName(event.type)},
    {QStringLiteral("success"), event.success},
    {QStringLiteral("cancelled"), event.cancelled},
    {QStringLiteral("timedOut"), event.timedOut},
    {QStringLiteral("resourceLimited"), event.resourceLimited},
    {QStringLiteral("completedBytes"), encodeInteger(event.completedBytes)},
    {QStringLiteral("totalBytes"), encodeInteger(event.totalBytes)},
    {QStringLiteral("stage"), event.stage},
    {QStringLiteral("errorMessage"), event.errorMessage},
    {QStringLiteral("exceededLimit"), event.exceededLimit},
    {QStringLiteral("temporaryDatabasePath"), event.temporaryDatabasePath},
    {QStringLiteral("destinationDatabasePath"), event.destinationDatabasePath},
    {QStringLiteral("candidateExists"), event.candidateExists},
    {QStringLiteral("candidateAcceptable"), event.candidateAcceptable},
    {QStringLiteral("sourceBytes"), encodeInteger(event.sourceBytes)},
    {QStringLiteral("requiredBytes"), encodeInteger(event.requiredBytes)},
    {QStringLiteral("availableBytes"), encodeInteger(event.availableBytes)},
    {QStringLiteral("estimatedSnapshotBytes"), encodeInteger(event.estimatedSnapshotBytes)},
    {QStringLiteral("sourceDatabasePath"), event.sourceDatabasePath},
    {QStringLiteral("destinationDirectory"), event.destinationDirectory},
    {QStringLiteral("fileSystem"), event.fileSystem},
    {QStringLiteral("warningMessage"), event.warningMessage},
    {QStringLiteral("schemaVersion"), event.schemaVersion},
    {QStringLiteral("rowCounts"), rowCounts},
  };
  QByteArray encoded = compactObject(object);
  if (encoded.size() > kDatabaseRelocationHelperMaxEventBytes)
  {
    return std::unexpected(QStringLiteral("The relocation helper event is oversized."));
  }
  return encoded;
}

std::expected<DatabaseRelocationHelperEvent, QString>
  decodeDatabaseRelocationHelperEvent(const QByteArray& json)
{
  auto parsed = parseObject(json, kDatabaseRelocationHelperMaxEventBytes);
  if (!parsed)
  {
    return std::unexpected(parsed.error());
  }
  const auto fields = rejectUnknownFields(
    *parsed,
    {QStringLiteral("version"),
     QStringLiteral("type"),
     QStringLiteral("success"),
     QStringLiteral("cancelled"),
     QStringLiteral("timedOut"),
     QStringLiteral("resourceLimited"),
     QStringLiteral("completedBytes"),
     QStringLiteral("totalBytes"),
     QStringLiteral("stage"),
     QStringLiteral("errorMessage"),
     QStringLiteral("exceededLimit"),
     QStringLiteral("temporaryDatabasePath"),
     QStringLiteral("destinationDatabasePath"),
     QStringLiteral("candidateExists"),
     QStringLiteral("candidateAcceptable"),
     QStringLiteral("sourceBytes"),
     QStringLiteral("requiredBytes"),
     QStringLiteral("availableBytes"),
     QStringLiteral("estimatedSnapshotBytes"),
     QStringLiteral("sourceDatabasePath"),
     QStringLiteral("destinationDirectory"),
     QStringLiteral("fileSystem"),
     QStringLiteral("warningMessage"),
     QStringLiteral("schemaVersion"),
     QStringLiteral("rowCounts")});
  if (!fields)
  {
    return std::unexpected(fields.error());
  }
  const auto version = parsed->value(QStringLiteral("version"));
  if (
    !version.isDouble()
    || version.toInt(std::numeric_limits<int>::min())
         != kDatabaseRelocationHelperProtocolVersion)
  {
    return std::unexpected(QStringLiteral("Unsupported relocation helper protocol version."));
  }
  auto type = parseString(*parsed, QStringLiteral("type"), false).and_then(parseEventType);
  auto completed = parseInteger(*parsed, QStringLiteral("completedBytes"), true);
  auto total = parseInteger(*parsed, QStringLiteral("totalBytes"), true);
  auto sourceBytes = parseInteger(*parsed, QStringLiteral("sourceBytes"), true);
  auto requiredBytes = parseInteger(*parsed, QStringLiteral("requiredBytes"), true);
  auto availableBytes = parseInteger(*parsed, QStringLiteral("availableBytes"), true);
  auto estimatedSnapshotBytes =
    parseInteger(*parsed, QStringLiteral("estimatedSnapshotBytes"), true);
  if (!type)
  {
    return std::unexpected(type.error());
  }
  if (!completed)
  {
    return std::unexpected(completed.error());
  }
  if (!total)
  {
    return std::unexpected(total.error());
  }
  if (!sourceBytes)
  {
    return std::unexpected(sourceBytes.error());
  }
  if (!requiredBytes)
  {
    return std::unexpected(requiredBytes.error());
  }
  if (!availableBytes)
  {
    return std::unexpected(availableBytes.error());
  }
  if (!estimatedSnapshotBytes)
  {
    return std::unexpected(estimatedSnapshotBytes.error());
  }
  for (const QString& booleanField :
       {QStringLiteral("success"),
        QStringLiteral("cancelled"),
        QStringLiteral("timedOut"),
        QStringLiteral("resourceLimited")})
  {
    if (!parsed->value(booleanField).isBool())
    {
      return std::unexpected(QStringLiteral("Field '%1' must be boolean.").arg(booleanField));
    }
  }
  for (const QString& stringField :
       {QStringLiteral("stage"),
        QStringLiteral("errorMessage"),
        QStringLiteral("exceededLimit"),
        QStringLiteral("temporaryDatabasePath"),
        QStringLiteral("destinationDatabasePath"),
        QStringLiteral("sourceDatabasePath"),
        QStringLiteral("destinationDirectory"),
        QStringLiteral("fileSystem"),
        QStringLiteral("warningMessage")})
  {
    if (!parsed->value(stringField).isString())
    {
      return std::unexpected(QStringLiteral("Field '%1' must be a string.").arg(stringField));
    }
  }
  const int terminalStates = static_cast<int>(parsed->value(QStringLiteral("success")).toBool())
                             + static_cast<int>(
                               parsed->value(QStringLiteral("cancelled")).toBool())
                             + static_cast<int>(parsed->value(QStringLiteral("timedOut")).toBool())
                             + static_cast<int>(
                               parsed->value(QStringLiteral("resourceLimited")).toBool());
  if (
    terminalStates > 1
    || (parsed->value(QStringLiteral("resourceLimited")).toBool()
        && parsed->value(QStringLiteral("exceededLimit")).toString().isEmpty()))
  {
    return std::unexpected(QStringLiteral("The relocation helper terminal status is invalid."));
  }
  if (
    !parsed->value(QStringLiteral("candidateExists")).isBool()
    || !parsed->value(QStringLiteral("candidateAcceptable")).isBool()
    || !parsed->value(QStringLiteral("schemaVersion")).isDouble()
    || !parsed->value(QStringLiteral("rowCounts")).isObject())
  {
    return std::unexpected(QStringLiteral("The relocation helper result metadata is invalid."));
  }

  DatabaseRelocationHelperEvent event;
  event.type = *type;
  event.success = parsed->value(QStringLiteral("success")).toBool();
  event.cancelled = parsed->value(QStringLiteral("cancelled")).toBool();
  event.timedOut = parsed->value(QStringLiteral("timedOut")).toBool();
  event.resourceLimited = parsed->value(QStringLiteral("resourceLimited")).toBool();
  event.completedBytes = *completed;
  event.totalBytes = *total;
  event.stage = parsed->value(QStringLiteral("stage")).toString();
  event.errorMessage = parsed->value(QStringLiteral("errorMessage")).toString();
  event.exceededLimit = parsed->value(QStringLiteral("exceededLimit")).toString();
  event.temporaryDatabasePath =
    parsed->value(QStringLiteral("temporaryDatabasePath")).toString();
  event.destinationDatabasePath =
    parsed->value(QStringLiteral("destinationDatabasePath")).toString();
  event.candidateExists = parsed->value(QStringLiteral("candidateExists")).toBool();
  event.candidateAcceptable = parsed->value(QStringLiteral("candidateAcceptable")).toBool();
  event.sourceBytes = *sourceBytes;
  event.requiredBytes = *requiredBytes;
  event.availableBytes = *availableBytes;
  event.estimatedSnapshotBytes = *estimatedSnapshotBytes;
  event.sourceDatabasePath =
    parsed->value(QStringLiteral("sourceDatabasePath")).toString();
  event.destinationDirectory = parsed->value(QStringLiteral("destinationDirectory")).toString();
  event.fileSystem = parsed->value(QStringLiteral("fileSystem")).toString();
  event.warningMessage = parsed->value(QStringLiteral("warningMessage")).toString();
  event.schemaVersion = parsed->value(QStringLiteral("schemaVersion")).toInt();
  const QJsonObject rowCounts = parsed->value(QStringLiteral("rowCounts")).toObject();
  for (auto iterator = rowCounts.constBegin(); iterator != rowCounts.constEnd(); ++iterator)
  {
    if (!iterator->isString())
    {
      return std::unexpected(
        QStringLiteral("Relocation helper row counts must be decimal strings."));
    }
    bool ok = false;
    const qint64 count = iterator->toString().toLongLong(&ok, 10);
    if (!ok || count < 0)
    {
      return std::unexpected(QStringLiteral("Relocation helper row count is invalid."));
    }
    event.rowCounts.insert(iterator.key(), count);
  }
  return event;
}

}  // namespace dedup
