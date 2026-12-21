#include "DatabaseQueryHelperProtocol.h"
#include "FileIdentityQt.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSet>
#include <QtCore/QtGlobal>
#include <limits>

namespace dedup {
namespace {

using Operation = DatabaseQueryHelperOperation;
using EventType = DatabaseQueryHelperEventType;

constexpr int maxFilesForOperation(const Operation operation)
{
  return operation == Operation::LoadBulkFiles
           ? kDatabaseQueryHelperMaxBulkProbeFiles
           : kDatabaseQueryHelperMaxFiles;
}

QString operationName(const Operation operation)
{
  switch (operation)
  {
    case Operation::LoadGroups:
      return QStringLiteral("load-groups");
    case Operation::LoadFiles:
      return QStringLiteral("load-files");
    case Operation::LoadBulkFiles:
      return QStringLiteral("load-bulk-files");
    case Operation::BuildLocationIndex:
      return QStringLiteral("build-location-index");
    case Operation::VerifyDuplicateGroupPage:
      return QStringLiteral("verify-duplicate-group-page");
    case Operation::VerifyCachePage:
      return QStringLiteral("verify-cache-page");
    case Operation::LoadDirectoryIssuePage:
      return QStringLiteral("load-directory-issue-page");
    case Operation::CountDirectoryIssues:
      return QStringLiteral("count-directory-issues");
    case Operation::LoadDirectoryIssuePreview:
      return QStringLiteral("load-directory-issue-preview");
    case Operation::InspectStorage:
      return QStringLiteral("inspect-storage");
  }
  return {};
}

std::expected<Operation, QString> parseOperation(const QString& value)
{
  if (value == QStringLiteral("load-groups"))
    return Operation::LoadGroups;
  if (value == QStringLiteral("load-files"))
    return Operation::LoadFiles;
  if (value == QStringLiteral("load-bulk-files"))
    return Operation::LoadBulkFiles;
  if (value == QStringLiteral("build-location-index"))
    return Operation::BuildLocationIndex;
  if (value == QStringLiteral("verify-duplicate-group-page"))
    return Operation::VerifyDuplicateGroupPage;
  if (value == QStringLiteral("verify-cache-page"))
    return Operation::VerifyCachePage;
  if (value == QStringLiteral("load-directory-issue-page"))
    return Operation::LoadDirectoryIssuePage;
  if (value == QStringLiteral("count-directory-issues"))
    return Operation::CountDirectoryIssues;
  if (value == QStringLiteral("load-directory-issue-preview"))
    return Operation::LoadDirectoryIssuePreview;
  if (value == QStringLiteral("inspect-storage"))
    return Operation::InspectStorage;
  return std::unexpected(QStringLiteral("Unsupported database query helper operation."));
}

QString eventTypeName(const EventType type)
{
  switch (type)
  {
    case EventType::Progress:
      return QStringLiteral("progress");
    case EventType::Data:
      return QStringLiteral("data");
    case EventType::Result:
      return QStringLiteral("result");
  }
  return {};
}

std::expected<EventType, QString> parseEventType(const QString& value)
{
  if (value == QStringLiteral("progress"))
    return EventType::Progress;
  if (value == QStringLiteral("data"))
    return EventType::Data;
  if (value == QStringLiteral("result"))
    return EventType::Result;
  return std::unexpected(QStringLiteral("Unsupported database query helper event type."));
}

QJsonValue integer(const qint64 value)
{
  return QString::number(value);
}

std::expected<qint64, QString> parseInteger(
  const QJsonObject& object, const QString& name, const bool required)
{
  const auto value = object.constFind(name);
  if (value == object.constEnd())
  {
    if (!required)
      return 0;
    return std::unexpected(QStringLiteral("Missing integer field '%1'.").arg(name));
  }
  if (!value->isString())
    return std::unexpected(QStringLiteral("Field '%1' must be a decimal string.").arg(name));
  bool ok = false;
  const qint64 result = value->toString().toLongLong(&ok, 10);
  if (!ok)
    return std::unexpected(QStringLiteral("Field '%1' is not a valid integer.").arg(name));
  return result;
}

std::expected<QString, QString> parseString(
  const QJsonObject& object, const QString& name, const bool allowEmpty)
{
  const auto value = object.constFind(name);
  if (value == object.constEnd() || !value->isString())
    return std::unexpected(QStringLiteral("Missing or invalid string field '%1'.").arg(name));
  if (!allowEmpty && value->toString().isEmpty())
    return std::unexpected(QStringLiteral("Field '%1' must not be empty.").arg(name));
  return value->toString();
}

std::expected<void, QString> rejectUnknown(
  const QJsonObject& object, const QSet<QString>& allowed);

QJsonObject encodeStorageObjectFootprint(
  const DatabaseManager::StorageObjectFootprint& object)
{
  return {
    {QStringLiteral("name"), object.name},
    {QStringLiteral("type"), object.type},
    {QStringLiteral("bytes"), integer(object.bytes)},
    {QStringLiteral("rows"), integer(object.rows)},
  };
}

std::expected<DatabaseManager::StorageObjectFootprint, QString>
  decodeStorageObjectFootprint(const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("A storage object footprint is not an object."));
  const QJsonObject object = value.toObject();
  if (auto fields = rejectUnknown(
        object, {QStringLiteral("name"), QStringLiteral("type"), QStringLiteral("bytes"),
                 QStringLiteral("rows")});
      !fields)
    return std::unexpected(fields.error());
  const auto name = parseString(object, QStringLiteral("name"), false);
  const auto type = parseString(object, QStringLiteral("type"), false);
  const auto bytes = parseInteger(object, QStringLiteral("bytes"), true);
  const auto rows = parseInteger(object, QStringLiteral("rows"), true);
  if (!name || !type || !bytes || !rows || name->size() > 32768 || type->size() > 32768
      || *bytes < -1 || *rows < -1)
    return std::unexpected(QStringLiteral("A storage object footprint has invalid fields."));
  DatabaseManager::StorageObjectFootprint result;
  result.name = *name;
  result.type = *type;
  result.bytes = *bytes;
  result.rows = *rows;
  return result;
}

QJsonObject encodeStorageRetention(const dedup::StorageRetentionPage& page)
{
  QJsonArray sessions;
  for (const auto& row : page.sessions)
  {
    sessions.push_back(QJsonObject{
      {QStringLiteral("sessionId"), integer(row.sessionId)},
      {QStringLiteral("createdMs"), integer(row.createdMs)},
      {QStringLiteral("scopes"), QJsonArray::fromStringList(row.scopes)},
      {QStringLiteral("moreScopes"), row.moreScopes},
      {QStringLiteral("reason"), integer(static_cast<int>(row.reason))}});
  }
  return {
    {QStringLiteral("available"), page.available},
    {QStringLiteral("moreAvailable"), page.moreAvailable},
    {QStringLiteral("beforeSessionId"), integer(page.beforeSessionId)},
    {QStringLiteral("nextBeforeSessionId"), integer(page.nextBeforeSessionId)},
    {QStringLiteral("measuredAtMs"), integer(page.measuredAtMs)},
    {QStringLiteral("sessions"), sessions},
    {QStringLiteral("errorMessage"), page.errorMessage}};
}

std::expected<dedup::StorageRetentionPage, QString> decodeStorageRetention(const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("The retained-scan page is invalid."));
  const QJsonObject object = value.toObject();
  if (auto fields = rejectUnknown(object, {
        QStringLiteral("available"), QStringLiteral("moreAvailable"),
        QStringLiteral("beforeSessionId"), QStringLiteral("nextBeforeSessionId"),
        QStringLiteral("measuredAtMs"), QStringLiteral("sessions"), QStringLiteral("errorMessage")});
      !fields)
    return std::unexpected(fields.error());
  const auto before = parseInteger(object, QStringLiteral("beforeSessionId"), true);
  const auto next = parseInteger(object, QStringLiteral("nextBeforeSessionId"), true);
  const auto measured = parseInteger(object, QStringLiteral("measuredAtMs"), true);
  const auto error = parseString(object, QStringLiteral("errorMessage"), true);
  const QJsonValue sessions = object.value(QStringLiteral("sessions"));
  if (!before || *before < 0 || !next || *next < 0 || !measured || *measured < 0 || !error
      || !object.value(QStringLiteral("available")).isBool()
      || !object.value(QStringLiteral("moreAvailable")).isBool()
      || !sessions.isArray()
      || sessions.toArray().size() > dedup::kMaximumStorageRetentionSessions)
    return std::unexpected(QStringLiteral("The retained-scan page has invalid fields."));
  dedup::StorageRetentionPage result;
  result.available = object.value(QStringLiteral("available")).toBool();
  result.moreAvailable = object.value(QStringLiteral("moreAvailable")).toBool();
  result.beforeSessionId = *before;
  result.nextBeforeSessionId = *next;
  result.measuredAtMs = *measured;
  result.errorMessage = *error;
  if (result.moreAvailable && result.nextBeforeSessionId == 0)
    return std::unexpected(QStringLiteral("The retained-scan page has no continuation cursor."));
  for (const QJsonValue& entry : sessions.toArray())
  {
    if (!entry.isObject())
      return std::unexpected(QStringLiteral("A retained-scan entry is invalid."));
    const QJsonObject item = entry.toObject();
    if (auto fields = rejectUnknown(item, {
          QStringLiteral("sessionId"), QStringLiteral("createdMs"), QStringLiteral("scopes"),
          QStringLiteral("moreScopes"), QStringLiteral("reason")}); !fields)
      return std::unexpected(fields.error());
    const auto id = parseInteger(item, QStringLiteral("sessionId"), true);
    const auto created = parseInteger(item, QStringLiteral("createdMs"), true);
    const auto reason = parseInteger(item, QStringLiteral("reason"), true);
    const QJsonValue scopes = item.value(QStringLiteral("scopes"));
    if (!id || *id <= 0 || !created || !reason || *reason < 0
        || *reason > static_cast<int>(dedup::StorageRetentionReason::InspectionIncomplete)
        || !item.value(QStringLiteral("moreScopes")).isBool()
        || !scopes.isArray() || scopes.toArray().size() > 2)
      return std::unexpected(QStringLiteral("A retained-scan entry has invalid fields."));
    dedup::StorageRetainedSession row;
    row.sessionId = *id;
    row.createdMs = *created;
    row.reason = static_cast<dedup::StorageRetentionReason>(*reason);
    row.moreScopes = item.value(QStringLiteral("moreScopes")).toBool();
    for (const QJsonValue& scope : scopes.toArray())
    {
      if (!scope.isString() || scope.toString().isEmpty() || scope.toString().size() > 32768)
        return std::unexpected(QStringLiteral("A retained-scan scope is invalid."));
      row.scopes.push_back(scope.toString());
    }
    result.sessions.push_back(std::move(row));
  }
  return result;
}

QJsonObject encodeStorageDiagnostics(const DatabaseManager::StorageDiagnostics& diagnostics)
{
  QJsonArray largestObjects;
  for (const auto& object : diagnostics.largestObjects)
    largestObjects.push_back(encodeStorageObjectFootprint(object));
  return {
    {QStringLiteral("available"), diagnostics.available},
    {QStringLiteral("summaryComplete"), diagnostics.summaryComplete},
    {QStringLiteral("detailsRequested"), diagnostics.detailsRequested},
    {QStringLiteral("detailsComplete"), diagnostics.detailsComplete},
    {QStringLiteral("retentionRequested"), diagnostics.retentionRequested},
    {QStringLiteral("retention"), encodeStorageRetention(diagnostics.retention)},
    {QStringLiteral("measuredAtMs"), integer(diagnostics.measuredAtMs)},
    {QStringLiteral("databasePath"), diagnostics.databasePath},
    {QStringLiteral("mainBytes"), integer(diagnostics.mainBytes)},
    {QStringLiteral("walBytes"), integer(diagnostics.walBytes)},
    {QStringLiteral("shmBytes"), integer(diagnostics.shmBytes)},
    {QStringLiteral("journalBytes"), integer(diagnostics.journalBytes)},
    {QStringLiteral("pageSize"), integer(diagnostics.pageSize)},
    {QStringLiteral("pageCount"), integer(diagnostics.pageCount)},
    {QStringLiteral("freelistPages"), integer(diagnostics.freelistPages)},
    {QStringLiteral("allocatedBytes"), integer(diagnostics.allocatedBytes)},
    {QStringLiteral("reclaimableBytes"), integer(diagnostics.reclaimableBytes)},
    {QStringLiteral("autoVacuumMode"), integer(diagnostics.autoVacuumMode)},
    {QStringLiteral("schemaVersion"), integer(diagnostics.schemaVersion)},
    {QStringLiteral("discoverySessions"), integer(diagnostics.discoverySessions)},
    {QStringLiteral("resumableSessions"), integer(diagnostics.resumableSessions)},
    {QStringLiteral("retiredSessions"), integer(diagnostics.retiredSessions)},
    {QStringLiteral("discoverySpoolRows"), integer(diagnostics.discoverySpoolRows)},
    {QStringLiteral("discoveryFileRows"), integer(diagnostics.discoveryFileRows)},
    {QStringLiteral("discoveryDirectoryRows"), integer(diagnostics.discoveryDirectoryRows)},
    {QStringLiteral("validationStateRows"), integer(diagnostics.validationStateRows)},
    {QStringLiteral("canonicalFileRows"), integer(diagnostics.canonicalFileRows)},
    {QStringLiteral("objectBreakdownAvailable"), diagnostics.objectBreakdownAvailable},
    {QStringLiteral("largestObjects"), largestObjects},
    {QStringLiteral("objectBreakdownError"), diagnostics.objectBreakdownError},
    {QStringLiteral("errorMessage"), diagnostics.errorMessage},
  };
}

std::expected<DatabaseManager::StorageDiagnostics, QString> decodeStorageDiagnostics(
  const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("The storage diagnostics result is not an object."));
  const QJsonObject object = value.toObject();
  if (auto fields = rejectUnknown(
        object,
        {QStringLiteral("available"), QStringLiteral("summaryComplete"),
         QStringLiteral("detailsRequested"), QStringLiteral("detailsComplete"),
         QStringLiteral("retentionRequested"), QStringLiteral("retention"),
         QStringLiteral("measuredAtMs"), QStringLiteral("databasePath"),
         QStringLiteral("mainBytes"), QStringLiteral("walBytes"), QStringLiteral("shmBytes"),
         QStringLiteral("journalBytes"), QStringLiteral("pageSize"), QStringLiteral("pageCount"),
         QStringLiteral("freelistPages"), QStringLiteral("allocatedBytes"),
         QStringLiteral("reclaimableBytes"), QStringLiteral("autoVacuumMode"),
         QStringLiteral("schemaVersion"), QStringLiteral("discoverySessions"),
         QStringLiteral("resumableSessions"), QStringLiteral("retiredSessions"),
         QStringLiteral("discoverySpoolRows"), QStringLiteral("discoveryFileRows"),
         QStringLiteral("discoveryDirectoryRows"), QStringLiteral("validationStateRows"),
         QStringLiteral("canonicalFileRows"), QStringLiteral("objectBreakdownAvailable"),
         QStringLiteral("largestObjects"), QStringLiteral("objectBreakdownError"),
         QStringLiteral("errorMessage")});
      !fields)
    return std::unexpected(fields.error());

  const auto available = object.constFind(QStringLiteral("available"));
  for (const QString& field : {QStringLiteral("summaryComplete"),
       QStringLiteral("detailsRequested"), QStringLiteral("detailsComplete"),
       QStringLiteral("retentionRequested")})
  {
    if (object.contains(field) && !object.value(field).isBool())
      return std::unexpected(QStringLiteral("The storage completeness field is invalid."));
  }
  const auto measuredAtMs = parseInteger(object, QStringLiteral("measuredAtMs"), false);
  if (!measuredAtMs || *measuredAtMs < 0)
    return std::unexpected(QStringLiteral("The storage measurement time is invalid."));
  const auto objectAvailable = object.constFind(QStringLiteral("objectBreakdownAvailable"));
  const auto databasePath = parseString(object, QStringLiteral("databasePath"), true);
  const auto mainBytes = parseInteger(object, QStringLiteral("mainBytes"), true);
  const auto walBytes = parseInteger(object, QStringLiteral("walBytes"), true);
  const auto shmBytes = parseInteger(object, QStringLiteral("shmBytes"), true);
  const auto journalBytes = parseInteger(object, QStringLiteral("journalBytes"), true);
  const auto pageSize = parseInteger(object, QStringLiteral("pageSize"), true);
  const auto pageCount = parseInteger(object, QStringLiteral("pageCount"), true);
  const auto freelistPages = parseInteger(object, QStringLiteral("freelistPages"), true);
  const auto allocatedBytes = parseInteger(object, QStringLiteral("allocatedBytes"), true);
  const auto reclaimableBytes = parseInteger(object, QStringLiteral("reclaimableBytes"), true);
  const auto autoVacuumMode = parseInteger(object, QStringLiteral("autoVacuumMode"), true);
  const auto schemaVersion = parseInteger(object, QStringLiteral("schemaVersion"), true);
  const auto discoverySessions = parseInteger(object, QStringLiteral("discoverySessions"), true);
  const auto resumableSessions = parseInteger(object, QStringLiteral("resumableSessions"), true);
  const auto retiredSessions = parseInteger(object, QStringLiteral("retiredSessions"), true);
  const auto discoverySpoolRows = parseInteger(object, QStringLiteral("discoverySpoolRows"), true);
  const auto discoveryFileRows = parseInteger(object, QStringLiteral("discoveryFileRows"), true);
  const auto discoveryDirectoryRows = parseInteger(object, QStringLiteral("discoveryDirectoryRows"), true);
  const auto validationStateRows = parseInteger(object, QStringLiteral("validationStateRows"), true);
  const auto canonicalFileRows = parseInteger(object, QStringLiteral("canonicalFileRows"), true);
  const auto objectBreakdownError = parseString(object, QStringLiteral("objectBreakdownError"), true);
  const auto errorMessage = parseString(object, QStringLiteral("errorMessage"), true);
  const auto largest = object.constFind(QStringLiteral("largestObjects"));
  if (available == object.constEnd() || !available->isBool()
      || objectAvailable == object.constEnd() || !objectAvailable->isBool()
      || !databasePath || databasePath->size() > 32768 || !mainBytes || !walBytes || !shmBytes
      || !journalBytes || !pageSize || !pageCount || !freelistPages || !allocatedBytes
      || !reclaimableBytes || !autoVacuumMode || !schemaVersion || !discoverySessions
      || !resumableSessions || !retiredSessions || !discoverySpoolRows || !discoveryFileRows
      || !discoveryDirectoryRows || !validationStateRows || !canonicalFileRows
      || !objectBreakdownError || !errorMessage || largest == object.constEnd()
      || !largest->isArray() || largest->toArray().size() > kDatabaseQueryHelperMaxStorageObjectLimit
      || *mainBytes < 0 || *walBytes < -1 || *shmBytes < 0 || *journalBytes < 0
      || *pageSize < 0 || *pageCount < 0 || *freelistPages < 0 || *allocatedBytes < 0
      || *reclaimableBytes < 0 || *autoVacuumMode < 0 || *autoVacuumMode > std::numeric_limits<int>::max()
      || *schemaVersion < 0 || *schemaVersion > std::numeric_limits<int>::max())
    return std::unexpected(QStringLiteral("The storage diagnostics result has invalid fields."));

  DatabaseManager::StorageDiagnostics result;
  result.available = available->toBool();
  result.summaryComplete = object.value(QStringLiteral("summaryComplete")).toBool();
  result.detailsRequested = object.value(QStringLiteral("detailsRequested")).toBool();
  result.detailsComplete = object.value(QStringLiteral("detailsComplete")).toBool();
  result.retentionRequested = object.value(QStringLiteral("retentionRequested")).toBool();
  if (object.contains(QStringLiteral("retention")))
  {
    auto retention = decodeStorageRetention(object.value(QStringLiteral("retention")));
    if (!retention)
      return std::unexpected(retention.error());
    result.retention = std::move(*retention);
  }
  else if (result.retentionRequested)
    return std::unexpected(QStringLiteral("The requested retained-scan page is missing."));
  result.measuredAtMs = *measuredAtMs;
  result.databasePath = *databasePath;
  result.mainBytes = *mainBytes;
  result.walBytes = *walBytes;
  result.shmBytes = *shmBytes;
  result.journalBytes = *journalBytes;
  result.pageSize = *pageSize;
  result.pageCount = *pageCount;
  result.freelistPages = *freelistPages;
  result.allocatedBytes = *allocatedBytes;
  result.reclaimableBytes = *reclaimableBytes;
  result.autoVacuumMode = static_cast<int>(*autoVacuumMode);
  result.schemaVersion = static_cast<int>(*schemaVersion);
  result.discoverySessions = *discoverySessions;
  result.resumableSessions = *resumableSessions;
  result.retiredSessions = *retiredSessions;
  result.discoverySpoolRows = *discoverySpoolRows;
  result.discoveryFileRows = *discoveryFileRows;
  result.discoveryDirectoryRows = *discoveryDirectoryRows;
  result.validationStateRows = *validationStateRows;
  result.canonicalFileRows = *canonicalFileRows;
  result.objectBreakdownAvailable = objectAvailable->toBool();
  result.objectBreakdownError = *objectBreakdownError;
  result.errorMessage = *errorMessage;
  for (const QJsonValue& entry : largest->toArray())
  {
    auto decoded = decodeStorageObjectFootprint(entry);
    if (!decoded)
      return std::unexpected(decoded.error());
    result.largestObjects.push_back(std::move(*decoded));
  }
  return result;
}

std::expected<void, QString> rejectUnknown(
  const QJsonObject& object, const QSet<QString>& allowed)
{
  for (auto iterator = object.constBegin(); iterator != object.constEnd(); ++iterator)
  {
    if (!allowed.contains(iterator.key()))
      return std::unexpected(
        QStringLiteral("Unexpected database query helper field '%1'.").arg(iterator.key()));
  }
  return {};
}

std::expected<QJsonObject, QString> parseObject(
  const QByteArray& bytes, const qsizetype maximum)
{
  if (bytes.isEmpty() || bytes.size() > maximum || bytes.contains('\0'))
    return std::unexpected(QStringLiteral("The database query helper frame is empty or oversized."));
  QJsonParseError error;
  const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
  if (error.error != QJsonParseError::NoError || !document.isObject())
    return std::unexpected(QStringLiteral("The database query helper frame is not valid JSON."));
  return document.object();
}

QJsonObject encodeIdentity(const DatabaseStoragePhysicalIdentity& identity)
{
  return {
    {QStringLiteral("volumeSerial"), QString::number(identity.volumeSerial, 16)},
    {QStringLiteral("fileId"), QString::fromLatin1(identity.fileId.toHex())},
    {QStringLiteral("attributes"), QString::number(identity.attributes)},
    {QStringLiteral("reparseTag"), QString::number(identity.reparseTag)},
    {QStringLiteral("directory"), identity.directory},
  };
}

std::expected<DatabaseStoragePhysicalIdentity, QString> decodeIdentity(
  const QJsonValue& value, const QString& role)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("The %1 identity is not an object.").arg(role));
  const QJsonObject object = value.toObject();
  if (auto fields = rejectUnknown(
        object,
        {QStringLiteral("volumeSerial"), QStringLiteral("fileId"),
         QStringLiteral("attributes"), QStringLiteral("reparseTag"),
         QStringLiteral("directory")});
      !fields)
    return std::unexpected(fields.error());
  const auto volume = parseString(object, QStringLiteral("volumeSerial"), false);
  const auto fileId = parseString(object, QStringLiteral("fileId"), false);
  const auto attributes = parseString(object, QStringLiteral("attributes"), false);
  const auto reparseTag = parseString(object, QStringLiteral("reparseTag"), false);
  const auto directory = object.constFind(QStringLiteral("directory"));
  if (!volume || !fileId || !attributes || !reparseTag
      || directory == object.constEnd() || !directory->isBool())
    return std::unexpected(QStringLiteral("The %1 identity has invalid fields.").arg(role));
  bool volumeOk = false;
  bool attributesOk = false;
  bool reparseOk = false;
  const quint64 volumeNumber = volume->toULongLong(&volumeOk, 16);
  const quint64 attributesNumber = attributes->toULongLong(&attributesOk, 10);
  const quint64 reparseNumber = reparseTag->toULongLong(&reparseOk, 10);
  const QByteArray id = QByteArray::fromHex(fileId->toLatin1());
  if (!volumeOk || !attributesOk || !reparseOk || id.size() != 16
      || attributesNumber > std::numeric_limits<quint32>::max()
      || reparseNumber > std::numeric_limits<quint32>::max())
    return std::unexpected(QStringLiteral("The %1 identity is invalid.").arg(role));
  DatabaseStoragePhysicalIdentity result;
  result.volumeSerial = volumeNumber;
  result.fileId = id;
  result.attributes = static_cast<quint32>(attributesNumber);
  result.reparseTag = static_cast<quint32>(reparseNumber);
  result.directory = directory->toBool();
  if (!result.valid())
    return std::unexpected(QStringLiteral("The %1 identity is not usable.").arg(role));
  return result;
}

QJsonArray encodeStrings(const QStringList& values)
{
  QJsonArray result;
  for (const QString& value : values)
    result.push_back(value);
  return result;
}

std::expected<QStringList, QString> decodeStrings(
  const QJsonObject& object, const QString& name, const int maximum)
{
  const auto value = object.constFind(name);
  if (value == object.constEnd() || !value->isArray())
    return std::unexpected(QStringLiteral("Missing or invalid array field '%1'.").arg(name));
  const QJsonArray array = value->toArray();
  if (array.size() > maximum)
    return std::unexpected(QStringLiteral("Array field '%1' is too large.").arg(name));
  QStringList result;
  result.reserve(array.size());
  for (const QJsonValue& entry : array)
  {
    if (!entry.isString() || entry.toString().size() > 32768)
      return std::unexpected(QStringLiteral("Array field '%1' contains an invalid string.").arg(name));
    result.push_back(entry.toString());
  }
  return result;
}

QJsonObject encodeFile(const DuplicateFile& file)
{
  return {{QStringLiteral("path"), file.path},
          {QStringLiteral("sizeBytes"), integer(file.sizeBytes)},
          {QStringLiteral("width"), integer(file.width)},
          {QStringLiteral("height"), integer(file.height)},
          {QStringLiteral("createdMs"), integer(file.createdMs)},
          {QStringLiteral("modifiedMs"), integer(file.modifiedMs)},
          {QStringLiteral("accessedMs"), integer(file.accessedMs)},
          {QStringLiteral("oldestMs"), integer(file.oldestMs)},
          {QStringLiteral("newestMs"), integer(file.newestMs)},
          {QStringLiteral("mediaType"), integer(static_cast<int>(file.mediaType))},
          {QStringLiteral("belongsPartial"), file.belongsToPartialResult}};
}

std::expected<DuplicateFile, QString> decodeFile(const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("A query helper file is not an object."));
  const QJsonObject object = value.toObject();
  const auto path = parseString(object, QStringLiteral("path"), false);
  const auto size = parseInteger(object, QStringLiteral("sizeBytes"), true);
  const auto width = parseInteger(object, QStringLiteral("width"), true);
  const auto height = parseInteger(object, QStringLiteral("height"), true);
  const auto created = parseInteger(object, QStringLiteral("createdMs"), true);
  const auto modified = parseInteger(object, QStringLiteral("modifiedMs"), true);
  const auto accessed = parseInteger(object, QStringLiteral("accessedMs"), true);
  const auto oldest = parseInteger(object, QStringLiteral("oldestMs"), true);
  const auto newest = parseInteger(object, QStringLiteral("newestMs"), true);
  const auto media = parseInteger(object, QStringLiteral("mediaType"), true);
  const auto partial = object.constFind(QStringLiteral("belongsPartial"));
  if (!path || !size || !width || !height || !created || !modified || !accessed || !oldest
      || !newest || !media || partial == object.constEnd() || !partial->isBool()
      || *width < std::numeric_limits<int>::min() || *width > std::numeric_limits<int>::max()
      || *height < std::numeric_limits<int>::min() || *height > std::numeric_limits<int>::max()
      || *media < 1 || *media > 2)
    return std::unexpected(QStringLiteral("A query helper file has invalid fields."));
  DuplicateFile result;
  result.path = *path;
  result.sizeBytes = *size;
  result.width = static_cast<int>(*width);
  result.height = static_cast<int>(*height);
  result.createdMs = *created;
  result.modifiedMs = *modified;
  result.accessedMs = *accessed;
  result.oldestMs = *oldest;
  result.newestMs = *newest;
  result.mediaType = static_cast<MediaType>(*media);
  result.belongsToPartialResult = partial->toBool();
  return result;
}

QJsonObject encodeGroup(const DuplicateGroup& group)
{
  return {{QStringLiteral("key"), group.key},
          {QStringLiteral("hashHex"), group.hashHex},
          {QStringLiteral("sizeBytes"), integer(group.sizeBytes)},
          {QStringLiteral("width"), integer(group.width)},
          {QStringLiteral("height"), integer(group.height)},
          {QStringLiteral("occurrences"), integer(group.occurrences)},
          {QStringLiteral("totalBytes"), integer(group.totalBytes)},
          {QStringLiteral("oldestMs"), integer(group.oldestMs)},
          {QStringLiteral("newestMs"), integer(group.newestMs)},
          {QStringLiteral("mediaType"), integer(static_cast<int>(group.mediaType))},
          {QStringLiteral("samplePath"), group.samplePath},
          {QStringLiteral("containsPartial"), group.containsPartialResult}};
}

std::expected<DuplicateGroup, QString> decodeGroup(const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("The query helper group is not an object."));
  const QJsonObject object = value.toObject();
  const auto key = parseString(object, QStringLiteral("key"), false);
  const auto hash = parseString(object, QStringLiteral("hashHex"), false);
  const auto size = parseInteger(object, QStringLiteral("sizeBytes"), true);
  const auto width = parseInteger(object, QStringLiteral("width"), true);
  const auto height = parseInteger(object, QStringLiteral("height"), true);
  const auto occurrences = parseInteger(object, QStringLiteral("occurrences"), true);
  const auto total = parseInteger(object, QStringLiteral("totalBytes"), true);
  const auto oldest = parseInteger(object, QStringLiteral("oldestMs"), true);
  const auto newest = parseInteger(object, QStringLiteral("newestMs"), true);
  const auto media = parseInteger(object, QStringLiteral("mediaType"), true);
  const auto sample = parseString(object, QStringLiteral("samplePath"), true);
  const auto partial = object.constFind(QStringLiteral("containsPartial"));
  if (!key || !hash || !size || !width || !height || !occurrences || !total || !oldest
      || !newest || !media || !sample || partial == object.constEnd() || !partial->isBool()
      || *occurrences < 0 || *occurrences > std::numeric_limits<int>::max()
      || *width < std::numeric_limits<int>::min() || *width > std::numeric_limits<int>::max()
      || *height < std::numeric_limits<int>::min() || *height > std::numeric_limits<int>::max()
      || *media < 1 || *media > 2)
    return std::unexpected(QStringLiteral("The query helper group has invalid fields."));
  DuplicateGroup result;
  result.key = *key;
  result.hashHex = *hash;
  result.sizeBytes = *size;
  result.width = static_cast<int>(*width);
  result.height = static_cast<int>(*height);
  result.occurrences = static_cast<int>(*occurrences);
  result.totalBytes = *total;
  result.oldestMs = *oldest;
  result.newestMs = *newest;
  result.mediaType = static_cast<MediaType>(*media);
  result.samplePath = *sample;
  result.containsPartialResult = partial->toBool();
  return result;
}

QJsonObject encodeLocation(const DuplicateQueryService::LocationSummary& location)
{
  return {{QStringLiteral("locationKey"), QString::fromLatin1(location.locationKey.toBase64())},
          {QStringLiteral("displayPath"), location.displayPath},
          {QStringLiteral("totalCount"), integer(location.totalCount)},
          {QStringLiteral("markedCount"), integer(location.markedCount)}};
}

std::expected<DuplicateQueryService::LocationSummary, QString> decodeLocation(const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("A query helper location is not an object."));
  const QJsonObject object = value.toObject();
  const auto key = parseString(object, QStringLiteral("locationKey"), false);
  const auto path = parseString(object, QStringLiteral("displayPath"), false);
  const auto total = parseInteger(object, QStringLiteral("totalCount"), true);
  const auto marked = parseInteger(object, QStringLiteral("markedCount"), true);
  if (!key || !path || !total || !marked || *total < 0 || *marked < 0 || *marked > *total)
    return std::unexpected(QStringLiteral("A query helper location has invalid fields."));
  const QByteArray decoded = QByteArray::fromBase64(key->toLatin1());
  if (decoded.isEmpty())
    return std::unexpected(QStringLiteral("A query helper location has an empty key."));
  return DuplicateQueryService::LocationSummary{decoded, *path, *total, *marked};
}

QJsonObject encodeDirectoryIssueRecord(const DatabaseManager::DirectoryIssueRecord& record)
{
  return {{QStringLiteral("id"), integer(record.id)},
          {QStringLiteral("sessionId"), integer(record.sessionId)},
          {QStringLiteral("scopeOrdinal"), integer(record.scopeOrdinal)},
          {QStringLiteral("scopePathKey"), QString::fromLatin1(record.scopePathKey.toBase64())},
          {QStringLiteral("directoryPathKey"),
           QString::fromLatin1(record.directoryPathKey.toBase64())},
          {QStringLiteral("scopeLocator"), record.scopeLocator},
          {QStringLiteral("directoryLocator"), record.directoryLocator},
          {QStringLiteral("reasonCategory"),
           integer(static_cast<int>(record.reasonCategory))},
          {QStringLiteral("reason"), record.reason},
          {QStringLiteral("firstSeenMs"), integer(record.firstSeenMs)},
          {QStringLiteral("lastSeenMs"), integer(record.lastSeenMs)},
          {QStringLiteral("occurrenceCount"), integer(record.occurrenceCount)},
          {QStringLiteral("failureCode"), integer(record.failureCode)},
          {QStringLiteral("failureOperation"), integer(record.failureOperation)},
          {QStringLiteral("nativeErrorDomain"), integer(record.nativeErrorDomain)},
          {QStringLiteral("nativeError"), integer(record.nativeError)},
          {QStringLiteral("retryCount"), integer(record.retryCount)},
          {QStringLiteral("lastRetryMs"), integer(record.lastRetryMs)},
          {QStringLiteral("resolution"), integer(record.resolution)},
          {QStringLiteral("resolvedMs"), integer(record.resolvedMs)},
          {QStringLiteral("failureDetail"), record.failureDetail},
          {QStringLiteral("excluded"), record.excluded}};
}

std::expected<DatabaseManager::DirectoryIssueRecord, QString> decodeDirectoryIssueRecord(
  const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("A directory-issue record is not an object."));
  const QJsonObject object = value.toObject();
  if (auto fields = rejectUnknown(
        object,
        {QStringLiteral("id"), QStringLiteral("sessionId"), QStringLiteral("scopeOrdinal"),
         QStringLiteral("scopePathKey"), QStringLiteral("directoryPathKey"),
         QStringLiteral("scopeLocator"), QStringLiteral("directoryLocator"),
         QStringLiteral("reasonCategory"), QStringLiteral("reason"),
         QStringLiteral("firstSeenMs"), QStringLiteral("lastSeenMs"),
         QStringLiteral("occurrenceCount"), QStringLiteral("failureCode"),
         QStringLiteral("failureOperation"), QStringLiteral("nativeErrorDomain"),
         QStringLiteral("nativeError"), QStringLiteral("retryCount"),
         QStringLiteral("lastRetryMs"), QStringLiteral("resolution"),
         QStringLiteral("resolvedMs"), QStringLiteral("failureDetail"),
         QStringLiteral("excluded")});
      !fields)
    return std::unexpected(fields.error());
  const auto id = parseInteger(object, QStringLiteral("id"), true);
  const auto session = parseInteger(object, QStringLiteral("sessionId"), true);
  const auto ordinal = parseInteger(object, QStringLiteral("scopeOrdinal"), true);
  const auto scopeKey = parseString(object, QStringLiteral("scopePathKey"), true);
  const auto directoryKey = parseString(object, QStringLiteral("directoryPathKey"), true);
  const auto scope = parseString(object, QStringLiteral("scopeLocator"), false);
  const auto directory = parseString(object, QStringLiteral("directoryLocator"), false);
  const auto category = parseInteger(object, QStringLiteral("reasonCategory"), true);
  const auto reason = parseString(object, QStringLiteral("reason"), true);
  const auto firstSeen = parseInteger(object, QStringLiteral("firstSeenMs"), true);
  const auto lastSeen = parseInteger(object, QStringLiteral("lastSeenMs"), true);
  const auto occurrence = parseInteger(object, QStringLiteral("occurrenceCount"), true);
  const auto failureCode = parseInteger(object, QStringLiteral("failureCode"), true);
  const auto failureOperation = parseInteger(object, QStringLiteral("failureOperation"), true);
  const auto nativeDomain = parseInteger(object, QStringLiteral("nativeErrorDomain"), true);
  const auto nativeError = parseInteger(object, QStringLiteral("nativeError"), true);
  const auto retryCount = parseInteger(object, QStringLiteral("retryCount"), true);
  const auto lastRetry = parseInteger(object, QStringLiteral("lastRetryMs"), true);
  const auto resolution = parseInteger(object, QStringLiteral("resolution"), true);
  const auto resolved = parseInteger(object, QStringLiteral("resolvedMs"), true);
  const auto detail = parseString(object, QStringLiteral("failureDetail"), true);
  const auto excluded = object.constFind(QStringLiteral("excluded"));
  if (!id || !session || !ordinal || !scopeKey || !directoryKey || !scope || !directory
      || !category || !reason || !firstSeen || !lastSeen || !occurrence || !failureCode
      || !failureOperation || !nativeDomain || !nativeError || !retryCount || !lastRetry
      || !resolution || !resolved || !detail || excluded == object.constEnd()
      || !excluded->isBool()
      || *category < static_cast<int>(dedup::DirectoryIssueReasonCategory::SafeReopenFailure)
      || *category > static_cast<int>(dedup::DirectoryIssueReasonCategory::Other)
      || *resolution < static_cast<int>(dedup::DirectoryIssueResolution::Active)
      || *resolution > static_cast<int>(dedup::DirectoryIssueResolution::Resolved)
      || *occurrence < 0 || *retryCount < 0 || *nativeError < 0
      || *nativeError > std::numeric_limits<quint32>::max()
      || *ordinal < std::numeric_limits<int>::min()
      || *ordinal > std::numeric_limits<int>::max()
      || *failureCode < std::numeric_limits<int>::min()
      || *failureCode > std::numeric_limits<int>::max()
      || *failureOperation < std::numeric_limits<int>::min()
      || *failureOperation > std::numeric_limits<int>::max()
      || *nativeDomain < std::numeric_limits<int>::min()
      || *nativeDomain > std::numeric_limits<int>::max())
    return std::unexpected(QStringLiteral("A directory-issue record has invalid fields."));
  DatabaseManager::DirectoryIssueRecord result;
  result.id = *id;
  result.sessionId = *session;
  result.scopeOrdinal = static_cast<int>(*ordinal);
  result.scopePathKey = QByteArray::fromBase64(scopeKey->toLatin1());
  result.directoryPathKey = QByteArray::fromBase64(directoryKey->toLatin1());
  result.scopeLocator = *scope;
  result.directoryLocator = *directory;
  result.reasonCategory = static_cast<dedup::DirectoryIssueReasonCategory>(*category);
  result.reason = *reason;
  result.firstSeenMs = *firstSeen;
  result.lastSeenMs = *lastSeen;
  result.occurrenceCount = *occurrence;
  result.failureCode = static_cast<int>(*failureCode);
  result.failureOperation = static_cast<int>(*failureOperation);
  result.nativeErrorDomain = static_cast<int>(*nativeDomain);
  result.nativeError = static_cast<quint32>(*nativeError);
  result.retryCount = *retryCount;
  result.lastRetryMs = *lastRetry;
  result.resolution = static_cast<int>(*resolution);
  result.resolvedMs = *resolved;
  result.failureDetail = *detail;
  result.excluded = excluded->toBool();
  return result;
}

QJsonObject encodeDirectoryIssuePageRequest(
  const DatabaseManager::DirectoryIssuePageRequest& request)
{
  return {{QStringLiteral("currentSessionId"), integer(request.currentSessionId)},
          {QStringLiteral("sessionFilter"), integer(static_cast<int>(request.sessionFilter))},
          {QStringLiteral("activityFilter"), integer(static_cast<int>(request.activityFilter))},
          {QStringLiteral("searchText"), request.searchText},
          {QStringLiteral("scopeLocator"), request.scopeLocator},
          {QStringLiteral("reasonCategory"), integer(request.reasonCategory)},
          {QStringLiteral("beforeLastSeenMs"), integer(request.beforeLastSeenMs)},
          {QStringLiteral("beforeId"), integer(request.beforeId)},
          {QStringLiteral("pageSize"), integer(request.pageSize)},
          {QStringLiteral("enabledExcludedScopes"), encodeStrings(request.enabledExcludedScopes)}};
}

std::expected<DatabaseManager::DirectoryIssuePageRequest, QString>
decodeDirectoryIssuePageRequest(const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("The directory-issue page request is not an object."));
  const QJsonObject object = value.toObject();
  if (auto fields = rejectUnknown(
        object,
        {QStringLiteral("currentSessionId"), QStringLiteral("sessionFilter"),
         QStringLiteral("activityFilter"), QStringLiteral("searchText"),
         QStringLiteral("scopeLocator"), QStringLiteral("reasonCategory"),
         QStringLiteral("beforeLastSeenMs"), QStringLiteral("beforeId"),
         QStringLiteral("pageSize"), QStringLiteral("enabledExcludedScopes")});
      !fields)
    return std::unexpected(fields.error());
  const auto session = parseInteger(object, QStringLiteral("currentSessionId"), true);
  const auto sessionFilter = parseInteger(object, QStringLiteral("sessionFilter"), true);
  const auto activityFilter = parseInteger(object, QStringLiteral("activityFilter"), true);
  const auto search = parseString(object, QStringLiteral("searchText"), true);
  const auto scope = parseString(object, QStringLiteral("scopeLocator"), true);
  const auto category = parseInteger(object, QStringLiteral("reasonCategory"), true);
  const auto beforeSeen = parseInteger(object, QStringLiteral("beforeLastSeenMs"), true);
  const auto beforeId = parseInteger(object, QStringLiteral("beforeId"), true);
  const auto pageSize = parseInteger(object, QStringLiteral("pageSize"), true);
  const auto exclusions = decodeStrings(object, QStringLiteral("enabledExcludedScopes"),
                                         kDatabaseQueryHelperMaxScopes);
  if (!session || !sessionFilter || !activityFilter || !search || !scope || !category
      || !beforeSeen || !beforeId || !pageSize || !exclusions
      || *session < 0 || *sessionFilter < 0 || *sessionFilter > 1 || *activityFilter < 0
      || *activityFilter > 2 || *category < -1 || *category > 3 || *beforeSeen < 0
      || *beforeId < 0 || *pageSize < 1 || *pageSize > 100)
    return std::unexpected(QStringLiteral("The directory-issue page request has invalid fields."));
  DatabaseManager::DirectoryIssuePageRequest result;
  result.currentSessionId = *session;
  result.sessionFilter = static_cast<DatabaseManager::DirectoryIssueSessionFilter>(*sessionFilter);
  result.activityFilter = static_cast<DatabaseManager::DirectoryIssueActivityFilter>(*activityFilter);
  result.searchText = *search;
  result.scopeLocator = *scope;
  result.reasonCategory = static_cast<int>(*category);
  result.beforeLastSeenMs = *beforeSeen;
  result.beforeId = *beforeId;
  result.pageSize = static_cast<int>(*pageSize);
  result.enabledExcludedScopes = *exclusions;
  return result;
}

QJsonObject encodeDirectoryIssuePage(const DatabaseManager::DirectoryIssuePage& page)
{
  QJsonArray rows;
  for (const auto& row : page.rows)
    rows.push_back(encodeDirectoryIssueRecord(row));
  return {{QStringLiteral("rows"), std::move(rows)},
          {QStringLiteral("hasMore"), page.hasMore},
          {QStringLiteral("nextLastSeenMs"), integer(page.nextLastSeenMs)},
          {QStringLiteral("nextId"), integer(page.nextId)},
          {QStringLiteral("matchingCount"), integer(page.matchingCount)},
          {QStringLiteral("activeCount"), integer(page.activeCount)},
          {QStringLiteral("totalHistoryCount"), integer(page.totalHistoryCount)},
          {QStringLiteral("errorMessage"), page.errorMessage}};
}

std::expected<DatabaseManager::DirectoryIssuePage, QString> decodeDirectoryIssuePage(
  const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("The directory-issue page is not an object."));
  const QJsonObject object = value.toObject();
  if (auto fields = rejectUnknown(
        object,
        {QStringLiteral("rows"), QStringLiteral("hasMore"), QStringLiteral("nextLastSeenMs"),
         QStringLiteral("nextId"), QStringLiteral("matchingCount"),
         QStringLiteral("activeCount"), QStringLiteral("totalHistoryCount"),
         QStringLiteral("errorMessage")});
      !fields)
    return std::unexpected(fields.error());
  const auto rows = object.constFind(QStringLiteral("rows"));
  const auto hasMore = object.constFind(QStringLiteral("hasMore"));
  const auto nextSeen = parseInteger(object, QStringLiteral("nextLastSeenMs"), true);
  const auto nextId = parseInteger(object, QStringLiteral("nextId"), true);
  const auto matching = parseInteger(object, QStringLiteral("matchingCount"), true);
  const auto active = parseInteger(object, QStringLiteral("activeCount"), true);
  const auto history = parseInteger(object, QStringLiteral("totalHistoryCount"), true);
  const auto error = parseString(object, QStringLiteral("errorMessage"), true);
  if (rows == object.constEnd() || !rows->isArray() || rows->toArray().size() > 100
      || hasMore == object.constEnd() || !hasMore->isBool() || !nextSeen || !nextId
      || !matching || !active || !history || !error || *nextSeen < 0 || *nextId < 0
      || *matching < 0 || *active < 0 || *history < 0)
    return std::unexpected(QStringLiteral("The directory-issue page has invalid fields."));
  DatabaseManager::DirectoryIssuePage result;
  result.hasMore = hasMore->toBool();
  result.nextLastSeenMs = *nextSeen;
  result.nextId = *nextId;
  result.matchingCount = *matching;
  result.activeCount = *active;
  result.totalHistoryCount = *history;
  result.errorMessage = *error;
  for (const QJsonValue& item : rows->toArray())
  {
    auto decoded = decodeDirectoryIssueRecord(item);
    if (!decoded)
      return std::unexpected(decoded.error());
    result.rows.push_back(*decoded);
  }
  return result;
}

QJsonObject encodeDirectoryIssueCounts(const DatabaseManager::DirectoryIssueCounts& counts)
{
  QJsonObject object{{QStringLiteral("activeCount"), integer(counts.activeCount)},
                    {QStringLiteral("totalHistoryCount"), integer(counts.totalHistoryCount)},
                    {QStringLiteral("errorMessage"), counts.errorMessage}};
  // Omit the default value so a v3 helper/client from before the lazy-history
  // field remains able to exchange the ordinary full-count response.
  if (!counts.historyCountIncluded)
    object.insert(QStringLiteral("historyCountIncluded"), false);
  return object;
}

std::expected<DatabaseManager::DirectoryIssueCounts, QString> decodeDirectoryIssueCounts(
  const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("The directory-issue counts are not an object."));
  const QJsonObject object = value.toObject();
  if (auto fields = rejectUnknown(
        object,
        {QStringLiteral("activeCount"), QStringLiteral("totalHistoryCount"),
         QStringLiteral("errorMessage"), QStringLiteral("historyCountIncluded")});
      !fields)
    return std::unexpected(fields.error());
  const auto active = parseInteger(object, QStringLiteral("activeCount"), true);
  const auto history = parseInteger(object, QStringLiteral("totalHistoryCount"), true);
  const auto error = parseString(object, QStringLiteral("errorMessage"), true);
  const auto historyIncluded = object.constFind(QStringLiteral("historyCountIncluded"));
  if (!active || !history || !error || *active < 0 || *history < 0
      || (historyIncluded != object.constEnd() && !historyIncluded->isBool()))
    return std::unexpected(QStringLiteral("The directory-issue counts have invalid fields."));
  DatabaseManager::DirectoryIssueCounts result;
  result.activeCount = *active;
  result.totalHistoryCount = *history;
  result.historyCountIncluded =
    historyIncluded == object.constEnd() || historyIncluded->toBool();
  result.errorMessage = *error;
  return result;
}

QJsonArray encodeGroups(const QVector<DuplicateGroup>& values)
{
  QJsonArray result;
  for (const auto& value : values)
    result.push_back(encodeGroup(value));
  return result;
}

QJsonArray encodeFiles(const QVector<DuplicateFile>& values)
{
  QJsonArray result;
  for (const auto& value : values)
    result.push_back(encodeFile(value));
  return result;
}

QJsonArray encodeLocations(const QVector<DuplicateQueryService::LocationSummary>& values)
{
  QJsonArray result;
  for (const auto& value : values)
    result.push_back(encodeLocation(value));
  return result;
}

QJsonObject encodeCacheFinding(const DatabaseManager::CacheCleanupResult::Finding& finding)
{
  return {{QStringLiteral("pathKey"), QString::fromLatin1(finding.pathKey.toBase64())},
          {QStringLiteral("path"), finding.path},
          {QStringLiteral("scopePathKey"), QString::fromLatin1(finding.scopePathKey.toBase64())},
          {QStringLiteral("scopeLocator"), finding.scopeLocator},
          {QStringLiteral("reason"), integer(static_cast<int>(finding.reason))},
          {QStringLiteral("detail"), finding.detail}};
}

QJsonObject encodeSweepProgress(const DatabaseManager::CacheCleanupResult::SweepProgress& progress)
{
  return {{QStringLiteral("scopePathKey"), QString::fromLatin1(progress.scopePathKey.toBase64())},
          {QStringLiteral("scopeLocator"), progress.scopeLocator},
          {QStringLiteral("cursorPathKey"), QString::fromLatin1(progress.cursorPathKey.toBase64())},
          {QStringLiteral("cursorRowId"), integer(progress.cursorRowId)},
          {QStringLiteral("checkedPaths"), integer(progress.checkedPaths)},
          {QStringLiteral("removedPaths"), integer(progress.removedPaths)},
          {QStringLiteral("changedPaths"), integer(progress.changedPaths)},
          {QStringLiteral("unresolvedPaths"), integer(progress.unresolvedPaths)},
          {QStringLiteral("completed"), progress.completed},
          {QStringLiteral("moreRemaining"), progress.moreRemaining},
          {QStringLiteral("lastError"), progress.lastError}};
}

QJsonObject encodeSweepSeed(const DatabaseManager::CacheCleanupResult::SweepSeed& seed)
{
  return {{QStringLiteral("scopePathKey"), QString::fromLatin1(seed.scopePathKey.toBase64())},
          {QStringLiteral("scopeLocator"), seed.scopeLocator},
          {QStringLiteral("rootVolumeSerial"), QString::number(seed.rootVolumeSerial, 16)},
          {QStringLiteral("rootFileId"), QString::fromLatin1(seed.rootFileId.toBase64())},
          {QStringLiteral("authorized"), seed.authorized},
          {QStringLiteral("lastError"), seed.lastError}};
}

QJsonObject encodeContentRecheck(const DatabaseManager::CacheCleanupResult::ContentRecheckProof& proof)
{
  const auto& row = proof.expected;
  const auto& observed = proof.observed;
  return {
    {QStringLiteral("expected"), QJsonObject{
      {QStringLiteral("rowId"), integer(row.rowId)}, {QStringLiteral("fileId"), integer(row.fileId)},
      {QStringLiteral("path"), row.path},
      {QStringLiteral("pathKey"), QString::fromLatin1(row.pathKey.toBase64())},
      {QStringLiteral("physicalFileId"), QString::fromLatin1(row.physicalFileId.toHex())},
      {QStringLiteral("volumeSerial"), QString::number(row.volumeSerial)},
      {QStringLiteral("sizeBytes"), integer(row.sizeBytes)},
      {QStringLiteral("changeTime"), integer(row.changeTime100ns)},
      {QStringLiteral("linkCount"), QString::number(row.linkCount)},
      {QStringLiteral("attributes"), integer(row.attributes)},
      {QStringLiteral("reparseTag"), integer(row.reparseTag)},
      {QStringLiteral("createdMs"), integer(row.createdMs)},
      {QStringLiteral("modifiedMs"), integer(row.modifiedMs)},
      {QStringLiteral("accessedMs"), integer(row.accessedMs)},
      {QStringLiteral("mediaType"), integer(row.mediaType)},
      {QStringLiteral("lastSeenRun"), integer(row.lastSeenRun)}}},
    {QStringLiteral("group"), encodeGroup(proof.group)},
    {QStringLiteral("digest"), QString::fromLatin1(proof.digest.toHex())},
    {QStringLiteral("observed"), QJsonObject{
      {QStringLiteral("physicalFileId"), QString::fromLatin1(fileIdBytes(observed.fileId).toHex())},
      {QStringLiteral("volumeSerial"), QString::number(observed.volumeSerial)},
      {QStringLiteral("sizeBytes"), QString::number(observed.sizeBytes)},
      {QStringLiteral("changeTime"), integer(observed.changeTime)},
      {QStringLiteral("linkCount"), QString::number(observed.linkCount)},
      {QStringLiteral("attributes"), integer(observed.attributes)},
      {QStringLiteral("reparseTag"), integer(observed.reparseTag)},
      {QStringLiteral("deletePending"), observed.deletePending},
      {QStringLiteral("source"), integer(static_cast<int>(observed.source))},
      {QStringLiteral("finalPath"), QString::fromStdWString(observed.finalNormalizedPath.wstring())}}}};
}

std::expected<DatabaseManager::CacheCleanupResult::ContentRecheckProof, QString>
decodeContentRecheck(const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("A content-recheck proof is not an object."));
  const auto object = value.toObject();
  if (!object.value(QStringLiteral("expected")).isObject()
      || !object.value(QStringLiteral("observed")).isObject())
    return std::unexpected(QStringLiteral("A content-recheck proof has no snapshots."));
  const auto expected = object.value(QStringLiteral("expected")).toObject();
  const auto observed = object.value(QStringLiteral("observed")).toObject();
  const auto group = decodeGroup(object.value(QStringLiteral("group")));
  const auto digestText = parseString(object, QStringLiteral("digest"), false);
  const auto rowId = parseInteger(expected, QStringLiteral("rowId"), true);
  const auto fileId = parseInteger(expected, QStringLiteral("fileId"), true);
  const auto path = parseString(expected, QStringLiteral("path"), false);
  const auto pathKey = parseString(expected, QStringLiteral("pathKey"), false);
  const auto oldPhysical = parseString(expected, QStringLiteral("physicalFileId"), false);
  const auto newPhysical = parseString(observed, QStringLiteral("physicalFileId"), false);
  const auto oldSize = parseInteger(expected, QStringLiteral("sizeBytes"), true);
  const auto oldChange = parseInteger(expected, QStringLiteral("changeTime"), true);
  const auto newChange = parseInteger(observed, QStringLiteral("changeTime"), true);
  const auto oldAttributes = parseInteger(expected, QStringLiteral("attributes"), true);
  const auto newAttributes = parseInteger(observed, QStringLiteral("attributes"), true);
  const auto oldReparse = parseInteger(expected, QStringLiteral("reparseTag"), true);
  const auto newReparse = parseInteger(observed, QStringLiteral("reparseTag"), true);
  const auto created = parseInteger(expected, QStringLiteral("createdMs"), true);
  const auto modified = parseInteger(expected, QStringLiteral("modifiedMs"), true);
  const auto accessed = parseInteger(expected, QStringLiteral("accessedMs"), true);
  const auto media = parseInteger(expected, QStringLiteral("mediaType"), true);
  const auto run = parseInteger(expected, QStringLiteral("lastSeenRun"), true);
  const auto source = parseInteger(observed, QStringLiteral("source"), true);
  const auto finalPath = parseString(observed, QStringLiteral("finalPath"), false);
  const auto pending = observed.value(QStringLiteral("deletePending"));
  const auto unsignedField = [](const QJsonObject& fields, const QString& name)
    -> std::optional<quint64> {
    const auto field = fields.value(name);
    if (!field.isString() || field.toString().size() > 20 || field.toString().startsWith(QLatin1Char('-')))
      return std::nullopt;
    bool ok = false;
    const quint64 number = field.toString().toULongLong(&ok);
    return ok ? std::optional<quint64>{number} : std::nullopt;
  };
  const auto oldVolume = unsignedField(expected, QStringLiteral("volumeSerial"));
  const auto newVolume = unsignedField(observed, QStringLiteral("volumeSerial"));
  const auto oldLinks = unsignedField(expected, QStringLiteral("linkCount"));
  const auto newLinks = unsignedField(observed, QStringLiteral("linkCount"));
  const auto newSize = unsignedField(observed, QStringLiteral("sizeBytes"));
  const auto validU32 = [](const auto& number) {
    return number && *number >= 0
      && *number <= static_cast<qint64>(std::numeric_limits<quint32>::max());
  };
  if (!group || !digestText || digestText->size() != 64 || !rowId || *rowId <= 0
      || !fileId || *fileId <= 0 || *rowId != *fileId || !path || path->size() > 32768
      || !pathKey || pathKey->size() > 131072 || !oldPhysical || oldPhysical->size() != 32
      || !newPhysical || newPhysical->size() != 32 || !oldSize || *oldSize < 0
      || !oldChange || !newChange || !validU32(oldAttributes) || !validU32(newAttributes)
      || !validU32(oldReparse) || !validU32(newReparse) || !created || !modified || !accessed
      || !media || *media < 1 || *media > 2 || !run || *run <= 0 || !source
      || *source < 1 || *source > 2 || !finalPath || finalPath->size() > 32768
      || !pending.isBool() || pending.toBool() || !oldVolume || !newVolume
      || !oldLinks || !newLinks || !newSize
      || *newSize > static_cast<quint64>(std::numeric_limits<qint64>::max())
      || group->key.size() > 32768 || group->samplePath.size() > 32768
      || group->hashHex.size() != 64)
    return std::unexpected(QStringLiteral("A content-recheck proof has invalid fields."));
  DatabaseManager::CacheCleanupResult::ContentRecheckProof proof;
  proof.digest = QByteArray::fromHex(digestText->toLatin1());
  proof.group = *group;
  auto& row = proof.expected;
  row.rowId = *rowId; row.fileId = *fileId; row.path = *path;
  row.pathKey = QByteArray::fromBase64(pathKey->toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
  row.physicalFileId = QByteArray::fromHex(oldPhysical->toLatin1());
  row.volumeSerial = *oldVolume; row.sizeBytes = *oldSize; row.changeTime100ns = *oldChange;
  row.linkCount = *oldLinks; row.attributes = static_cast<quint32>(*oldAttributes);
  row.reparseTag = static_cast<quint32>(*oldReparse);
  row.createdMs = *created; row.modifiedMs = *modified; row.accessedMs = *accessed;
  row.mediaType = static_cast<int>(*media); row.lastSeenRun = *run;
  auto& identity = proof.observed;
  if (proof.digest.size() != 32 || row.physicalFileId.size() != 16 || row.pathKey.isEmpty()
      || !fileIdFromBytes(QByteArray::fromHex(newPhysical->toLatin1()), &identity.fileId)
      || QByteArray::fromHex(group->hashHex.toLatin1()).size() != 32)
    return std::unexpected(QStringLiteral("A content-recheck proof has invalid binary fields."));
  identity.volumeSerial = *newVolume; identity.sizeBytes = *newSize; identity.changeTime = *newChange;
  identity.linkCount = *newLinks; identity.attributes = static_cast<quint32>(*newAttributes);
  identity.reparseTag = static_cast<quint32>(*newReparse);
  identity.source = static_cast<PhysicalFileIdentity::Source>(*source);
  identity.finalNormalizedPath = std::filesystem::path(finalPath->toStdWString());
  return proof;
}

QJsonObject encodeCacheCleanup(const DatabaseManager::CacheCleanupResult& cleanup)
{
  QJsonArray rechecks;
  for (const auto& proof : cleanup.contentRechecks) rechecks.push_back(encodeContentRecheck(proof));
  QJsonArray findings;
  for (const auto& finding : cleanup.unresolvedFindings)
    findings.push_back(encodeCacheFinding(finding));
  QJsonArray progress;
  for (const auto& item : cleanup.sweepProgress)
    progress.push_back(encodeSweepProgress(item));
  QJsonArray seeds;
  for (const auto& seed : cleanup.sweepSeeds)
    seeds.push_back(encodeSweepSeed(seed));
  QJsonArray affectedPathKeys;
  for (const QByteArray& key : cleanup.affectedPathKeys)
    affectedPathKeys.push_back(QString::fromLatin1(key.toBase64()));
  QJsonArray impacts;
  for (const auto& impact : cleanup.affectedDuplicateGroups)
  {
    impacts.push_back(QJsonObject{
      {QStringLiteral("groupKey"), impact.groupKey},
      {QStringLiteral("hashHex"), impact.hashHex},
      {QStringLiteral("sizeBytes"), integer(impact.sizeBytes)},
      {QStringLiteral("mediaType"), integer(impact.mediaType)},
      {QStringLiteral("width"), integer(impact.width)},
      {QStringLiteral("height"), integer(impact.height)},
      {QStringLiteral("occurrencesBefore"), integer(impact.occurrencesBefore)},
      {QStringLiteral("occurrencesAfter"), integer(impact.occurrencesAfter)}});
  }
  return {{QStringLiteral("checkedPaths"), integer(cleanup.checkedPaths)},
          {QStringLiteral("groupVerification"), cleanup.groupVerification},
          {QStringLiteral("preserveUncertainRows"), cleanup.preserveUncertainRows},
          {QStringLiteral("contentRechecks"), rechecks},
          {QStringLiteral("deferredPathKeys"), encodeStrings(cleanup.deferredPathKeys)},
          {QStringLiteral("deferredReason"), cleanup.deferredReason},
          {QStringLiteral("removedPaths"), integer(cleanup.removedPaths)},
          {QStringLiteral("changedPaths"), integer(cleanup.changedPaths)},
          {QStringLiteral("unresolvedPaths"), integer(cleanup.unresolvedPaths)},
          // Keep the manual-run identity on every streamed row frame as well
          // as on the terminal aggregate.  The parent uses it when applying
          // cache_validation_file_state; dropping it here makes a resumed
          // ManualFull run see the same rows again indefinitely.
          {QStringLiteral("validationRunId"), integer(cleanup.validationRunId)},
          {QStringLiteral("targetGeneration"), integer(cleanup.targetGeneration)},
          {QStringLiteral("moreRemaining"), cleanup.moreRemaining},
          {QStringLiteral("cancelled"), cleanup.cancelled},
          {QStringLiteral("resumeAfterPathKey"), cleanup.resumeAfterPathKey},
          {QStringLiteral("resumeAfterPathKeyBlob"), QString::fromLatin1(cleanup.resumeAfterPathKeyBlob.toBase64())},
          {QStringLiteral("resumeAfterRowId"), integer(cleanup.resumeAfterRowId)},
          {QStringLiteral("resumeAfterLastAttemptMs"), integer(cleanup.resumeAfterLastAttemptMs)},
          {QStringLiteral("resumeAfterLastSuccessfulMs"),
           integer(cleanup.resumeAfterLastSuccessfulMs)},
          {QStringLiteral("resumeAfterFirstIndexedMs"), integer(cleanup.resumeAfterFirstIndexedMs)},
          {QStringLiteral("errorMessage"), cleanup.errorMessage},
          {QStringLiteral("stalePathKeys"), encodeStrings(cleanup.stalePathKeys)},
          {QStringLiteral("excludedPathKeys"), encodeStrings(cleanup.excludedPathKeys)},
          {QStringLiteral("changedPathKeys"), encodeStrings(cleanup.changedPathKeys)},
          {QStringLiteral("verifiedPathKeys"), encodeStrings(cleanup.verifiedPathKeys)},
          {QStringLiteral("affectedPathKeys"), affectedPathKeys},
          {QStringLiteral("affectedDuplicateGroupKeys"),
           encodeStrings(cleanup.affectedDuplicateGroupKeys)},
          {QStringLiteral("malformedRowsRemoved"), integer(cleanup.malformedRowsRemoved)},
          {QStringLiteral("duplicateGroupCountDelta"), integer(cleanup.duplicateGroupCountDelta)},
          {QStringLiteral("affectedDuplicateGroups"), impacts},
          {QStringLiteral("findings"), findings},
          {QStringLiteral("sweepProgress"), progress},
          {QStringLiteral("sweepSeeds"), seeds}};
}

std::expected<DatabaseManager::CacheCleanupResult, QString> decodeCacheCleanup(
  const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("The cache-verification result is not an object."));
  const QJsonObject object = value.toObject();
  const auto groupVerification = object.value(QStringLiteral("groupVerification"));
  const auto preserve = object.value(QStringLiteral("preserveUncertainRows"));
  const auto rechecks = object.value(QStringLiteral("contentRechecks"));
  const auto deferred = decodeStrings(object, QStringLiteral("deferredPathKeys"), 64);
  const auto deferredReason = parseString(object, QStringLiteral("deferredReason"), true);
  if (!groupVerification.isBool() || !preserve.isBool()
      || (groupVerification.toBool() && preserve.toBool())
      || !rechecks.isArray() || rechecks.toArray().size() > 64
      || !deferred || !deferredReason || deferredReason->size() > 32768
      || (!groupVerification.toBool() && !rechecks.toArray().isEmpty()))
    return std::unexpected(QStringLiteral("The group-verification proof payload is invalid."));
  const auto checked = parseInteger(object, QStringLiteral("checkedPaths"), true);
  const auto removed = parseInteger(object, QStringLiteral("removedPaths"), true);
  const auto changed = parseInteger(object, QStringLiteral("changedPaths"), true);
  const auto unresolved = parseInteger(object, QStringLiteral("unresolvedPaths"), true);
  // Zero run/snapshot identities denote an automatic-maintenance result.
  const auto validationRunId =
    parseInteger(object, QStringLiteral("validationRunId"), true);
  const auto targetGeneration =
    parseInteger(object, QStringLiteral("targetGeneration"), true);
  const auto cursorRow = parseInteger(object, QStringLiteral("resumeAfterRowId"), true);
  const auto cursorLastAttempt =
    parseInteger(object, QStringLiteral("resumeAfterLastAttemptMs"), true);
  const auto cursorLastSuccessful =
    parseInteger(object, QStringLiteral("resumeAfterLastSuccessfulMs"), true);
  const auto cursorFirstIndexed =
    parseInteger(object, QStringLiteral("resumeAfterFirstIndexedMs"), true);
  const auto cursorText = parseString(object, QStringLiteral("resumeAfterPathKey"), true);
  const auto cursorBlob = parseString(object, QStringLiteral("resumeAfterPathKeyBlob"), true);
  const auto error = parseString(object, QStringLiteral("errorMessage"), true);
  const auto more = object.constFind(QStringLiteral("moreRemaining"));
  const auto cancelled = object.constFind(QStringLiteral("cancelled"));
  const auto stale = decodeStrings(object, QStringLiteral("stalePathKeys"), 64);
  const auto excludedKeys = object.contains(QStringLiteral("excludedPathKeys"))
                              ? decodeStrings(object, QStringLiteral("excludedPathKeys"), 64)
                              : std::expected<QStringList, QString>{QStringList{}};
  const auto changedKeys = decodeStrings(object, QStringLiteral("changedPathKeys"), 64);
  const auto verified = decodeStrings(object, QStringLiteral("verifiedPathKeys"), 64);
  const auto affectedGroupKeys =
    decodeStrings(object, QStringLiteral("affectedDuplicateGroupKeys"), 64);
  const auto malformedRows = parseInteger(object, QStringLiteral("malformedRowsRemoved"), true);
  const auto groupCountDelta =
    parseInteger(object, QStringLiteral("duplicateGroupCountDelta"), true);
  if (!checked || !removed || !changed || !unresolved || !cursorRow || !cursorLastAttempt
      || !cursorLastSuccessful || !cursorFirstIndexed || !cursorText || !cursorBlob
      || !error || !stale || !excludedKeys || !changedKeys || !verified || !affectedGroupKeys
      || !malformedRows || !groupCountDelta || *checked < 0 || *checked > 64
      || *removed < 0 || *changed < 0 || *unresolved < 0 || *cursorRow < 0
      || *cursorLastAttempt < 0 || *cursorLastSuccessful < 0 || *cursorFirstIndexed < 0
      || !validationRunId || *validationRunId < 0
      || !targetGeneration || *targetGeneration < 0
      || *malformedRows < 0
      || more == object.constEnd() || !more->isBool()
      || cancelled == object.constEnd() || !cancelled->isBool())
    return std::unexpected(QStringLiteral("The cache-verification result has invalid counters."));
  DatabaseManager::CacheCleanupResult result;
  result.groupVerification = groupVerification.toBool();
  result.preserveUncertainRows = preserve.toBool();
  result.deferredPathKeys = *deferred;
  result.deferredReason = *deferredReason;
  for (const auto& entry : rechecks.toArray())
  {
    auto proof = decodeContentRecheck(entry);
    if (!proof) return std::unexpected(proof.error());
    result.contentRechecks.push_back(std::move(*proof));
  }
  result.checkedPaths = static_cast<int>(*checked);
  result.removedPaths = static_cast<int>(*removed);
  result.changedPaths = static_cast<int>(*changed);
  result.unresolvedPaths = static_cast<int>(*unresolved);
  // ManualFull requests carry a non-zero run id so completed rows are not
  // selected again on the next slice.
  result.validationRunId = *validationRunId;
  result.targetGeneration = *targetGeneration;
  result.moreRemaining = more->toBool();
  result.cancelled = cancelled->toBool();
  result.resumeAfterPathKey = *cursorText;
  result.resumeAfterPathKeyBlob = QByteArray::fromBase64(cursorBlob->toLatin1());
  result.resumeAfterRowId = *cursorRow;
  result.resumeAfterLastAttemptMs = *cursorLastAttempt;
  result.resumeAfterLastSuccessfulMs = *cursorLastSuccessful;
  result.resumeAfterFirstIndexedMs = *cursorFirstIndexed;
  result.errorMessage = *error;
  result.stalePathKeys = *stale;
  result.excludedPathKeys = *excludedKeys;
  result.changedPathKeys = *changedKeys;
  result.verifiedPathKeys = *verified;
  result.affectedDuplicateGroupKeys = *affectedGroupKeys;
  result.malformedRowsRemoved = static_cast<int>(*malformedRows);
  result.duplicateGroupCountDelta = *groupCountDelta;

  const QJsonArray findings = object.value(QStringLiteral("findings")).toArray();
  const QJsonArray progress = object.value(QStringLiteral("sweepProgress")).toArray();
  const QJsonArray seeds = object.value(QStringLiteral("sweepSeeds")).toArray();
  const QJsonArray affectedPathKeys = object.value(QStringLiteral("affectedPathKeys")).toArray();
  const QJsonArray impacts = object.value(QStringLiteral("affectedDuplicateGroups")).toArray();
  if (findings.size() > 64 || progress.size() > 64 || seeds.size() > 64
      || affectedPathKeys.size() > 64 || impacts.size() > 64)
    return std::unexpected(QStringLiteral("The cache-verification result is oversized."));
  for (const QJsonValue& entry : affectedPathKeys)
  {
    if (!entry.isString())
      return std::unexpected(QStringLiteral("An affected cache path key is invalid."));
    const QByteArray key = QByteArray::fromBase64(entry.toString().toLatin1());
    if (key.isEmpty())
      return std::unexpected(QStringLiteral("An affected cache path key is empty."));
    result.affectedPathKeys.push_back(key);
  }
  for (const QJsonValue& entry : impacts)
  {
    if (!entry.isObject())
      return std::unexpected(QStringLiteral("An affected duplicate group is invalid."));
    const QJsonObject item = entry.toObject();
    const auto groupKey = parseString(item, QStringLiteral("groupKey"), false);
    const auto hashHex = parseString(item, QStringLiteral("hashHex"), false);
    const auto sizeBytes = parseInteger(item, QStringLiteral("sizeBytes"), true);
    const auto mediaType = parseInteger(item, QStringLiteral("mediaType"), true);
    const auto width = parseInteger(item, QStringLiteral("width"), true);
    const auto height = parseInteger(item, QStringLiteral("height"), true);
    const auto before = parseInteger(item, QStringLiteral("occurrencesBefore"), true);
    const auto after = parseInteger(item, QStringLiteral("occurrencesAfter"), true);
    if (!groupKey || !hashHex || !sizeBytes || !mediaType || !width || !height || !before || !after
        || !dedup::isSha256HexDigest(*hashHex) || *sizeBytes < 0 || *mediaType < 1
        || *mediaType > 2 || *before < 0 || *after < 0)
      return std::unexpected(QStringLiteral("An affected duplicate group has invalid fields."));
    result.affectedDuplicateGroups.push_back({
      *groupKey, *hashHex, *sizeBytes, static_cast<int>(*mediaType), static_cast<int>(*width),
      static_cast<int>(*height), *before, *after});
  }
  for (const QJsonValue& entry : findings)
  {
    if (!entry.isObject())
      return std::unexpected(QStringLiteral("A cache finding is invalid."));
    const QJsonObject item = entry.toObject();
    const auto pathKey = parseString(item, QStringLiteral("pathKey"), false);
    const auto path = parseString(item, QStringLiteral("path"), false);
    const auto scopeKey = parseString(item, QStringLiteral("scopePathKey"), false);
    const auto scope = parseString(item, QStringLiteral("scopeLocator"), false);
    const auto reason = parseInteger(item, QStringLiteral("reason"), true);
    const auto detail = parseString(item, QStringLiteral("detail"), true);
    if (!pathKey || !path || !scopeKey || !scope || !reason || !detail || *reason < 0
        || *reason > static_cast<qint64>(DatabaseManager::CacheCleanupResult::FindingReason::Excluded))
      return std::unexpected(QStringLiteral("A cache finding has invalid fields."));
    result.unresolvedFindings.push_back({QByteArray::fromBase64(pathKey->toLatin1()), *path,
                                         QByteArray::fromBase64(scopeKey->toLatin1()), *scope,
                                         static_cast<DatabaseManager::CacheCleanupResult::FindingReason>(*reason),
                                         *detail});
  }
  for (const QJsonValue& entry : progress)
  {
    if (!entry.isObject())
      return std::unexpected(QStringLiteral("A cache sweep progress item is invalid."));
    const QJsonObject item = entry.toObject();
    const auto scopeKey = parseString(item, QStringLiteral("scopePathKey"), false);
    const auto scope = parseString(item, QStringLiteral("scopeLocator"), false);
    const auto cursor = parseString(item, QStringLiteral("cursorPathKey"), true);
    const auto rowId = parseInteger(item, QStringLiteral("cursorRowId"), true);
    const auto itemChecked = parseInteger(item, QStringLiteral("checkedPaths"), true);
    const auto itemRemoved = parseInteger(item, QStringLiteral("removedPaths"), true);
    const auto itemChanged = parseInteger(item, QStringLiteral("changedPaths"), true);
    const auto itemUnresolved = parseInteger(item, QStringLiteral("unresolvedPaths"), true);
    const auto lastError = parseString(item, QStringLiteral("lastError"), true);
    const auto completed = item.constFind(QStringLiteral("completed"));
    const auto itemMore = item.constFind(QStringLiteral("moreRemaining"));
    if (!scopeKey || !scope || !cursor || !rowId || !itemChecked || !itemRemoved || !itemChanged
        || !itemUnresolved || !lastError || completed == item.constEnd() || !completed->isBool()
        || itemMore == item.constEnd() || !itemMore->isBool())
      return std::unexpected(QStringLiteral("A cache sweep progress item has invalid fields."));
    result.sweepProgress.push_back({QByteArray::fromBase64(scopeKey->toLatin1()), *scope,
                                    QByteArray::fromBase64(cursor->toLatin1()), *rowId,
                                    *itemChecked, *itemRemoved, *itemChanged, *itemUnresolved,
                                    completed->toBool(), itemMore->toBool(), *lastError});
  }
  for (const QJsonValue& entry : seeds)
  {
    if (!entry.isObject())
      return std::unexpected(QStringLiteral("A cache sweep seed is invalid."));
    const QJsonObject item = entry.toObject();
    const auto scopeKey = parseString(item, QStringLiteral("scopePathKey"), false);
    const auto scope = parseString(item, QStringLiteral("scopeLocator"), false);
    const auto volumeText = parseString(item, QStringLiteral("rootVolumeSerial"), false);
    const auto fileId = parseString(item, QStringLiteral("rootFileId"), true);
    const auto lastError = parseString(item, QStringLiteral("lastError"), true);
    const auto authorized = item.constFind(QStringLiteral("authorized"));
    bool volumeOk = false;
    const quint64 volume = volumeText ? volumeText->toULongLong(&volumeOk, 16) : 0;
    if (!scopeKey || !scope || !volumeText || !volumeOk || !fileId || !lastError
        || authorized == item.constEnd() || !authorized->isBool())
      return std::unexpected(QStringLiteral("A cache sweep seed has invalid fields."));
    result.sweepSeeds.push_back({QByteArray::fromBase64(scopeKey->toLatin1()), *scope,
                                 volume, QByteArray::fromBase64(fileId->toLatin1()),
                                 authorized->toBool(), *lastError});
  }
  return result;
}

QJsonObject encodeOverviewMetrics(const DuplicateQueryService::OverviewMetrics& metrics)
{
  return {
    {QStringLiteral("totalGroupCount"), integer(metrics.totalGroupCount)},
    {QStringLiteral("totalReclaimableBytes"), integer(metrics.totalReclaimableBytes)},
    {QStringLiteral("photoGroupCount"), integer(metrics.photoGroupCount)},
    {QStringLiteral("photoReclaimableBytes"), integer(metrics.photoReclaimableBytes)},
    {QStringLiteral("videoGroupCount"), integer(metrics.videoGroupCount)},
    {QStringLiteral("videoReclaimableBytes"), integer(metrics.videoReclaimableBytes)},
    {QStringLiteral("highCopyGroupCount"), integer(metrics.highCopyGroupCount)},
    {QStringLiteral("highCopyReclaimableBytes"), integer(metrics.highCopyReclaimableBytes)},
    {QStringLiteral("valid"), metrics.valid},
  };
}

std::expected<DuplicateQueryService::OverviewMetrics, QString> decodeOverviewMetrics(
  const QJsonValue& value)
{
  if (!value.isObject())
    return std::unexpected(QStringLiteral("The overview metrics payload is not an object."));
  const QJsonObject object = value.toObject();
  if (auto fields = rejectUnknown(
        object,
        {QStringLiteral("totalGroupCount"), QStringLiteral("totalReclaimableBytes"),
         QStringLiteral("photoGroupCount"), QStringLiteral("photoReclaimableBytes"),
         QStringLiteral("videoGroupCount"), QStringLiteral("videoReclaimableBytes"),
         QStringLiteral("highCopyGroupCount"), QStringLiteral("highCopyReclaimableBytes"),
         QStringLiteral("valid")});
      !fields)
    return std::unexpected(fields.error());
  const auto totalGroupCount = parseInteger(object, QStringLiteral("totalGroupCount"), true);
  const auto totalReclaimableBytes = parseInteger(object, QStringLiteral("totalReclaimableBytes"), true);
  const auto photoGroupCount = parseInteger(object, QStringLiteral("photoGroupCount"), true);
  const auto photoReclaimableBytes = parseInteger(object, QStringLiteral("photoReclaimableBytes"), true);
  const auto videoGroupCount = parseInteger(object, QStringLiteral("videoGroupCount"), true);
  const auto videoReclaimableBytes = parseInteger(object, QStringLiteral("videoReclaimableBytes"), true);
  const auto highCopyGroupCount = parseInteger(object, QStringLiteral("highCopyGroupCount"), true);
  const auto highCopyReclaimableBytes = parseInteger(object, QStringLiteral("highCopyReclaimableBytes"), true);
  const auto valid = object.constFind(QStringLiteral("valid"));
  if (!totalGroupCount || !totalReclaimableBytes || !photoGroupCount || !photoReclaimableBytes
      || !videoGroupCount || !videoReclaimableBytes || !highCopyGroupCount || !highCopyReclaimableBytes
      || valid == object.constEnd() || !valid->isBool()
      || *totalGroupCount < 0 || *totalReclaimableBytes < 0
      || *photoGroupCount < 0 || *photoReclaimableBytes < 0
      || *videoGroupCount < 0 || *videoReclaimableBytes < 0
      || *highCopyGroupCount < 0 || *highCopyReclaimableBytes < 0
      || *photoGroupCount > *totalGroupCount || *videoGroupCount > *totalGroupCount
      || *highCopyGroupCount > *totalGroupCount)
    return std::unexpected(QStringLiteral("The overview metrics payload has invalid fields."));
  DuplicateQueryService::OverviewMetrics metrics;
  metrics.totalGroupCount = *totalGroupCount;
  metrics.totalReclaimableBytes = *totalReclaimableBytes;
  metrics.photoGroupCount = *photoGroupCount;
  metrics.photoReclaimableBytes = *photoReclaimableBytes;
  metrics.videoGroupCount = *videoGroupCount;
  metrics.videoReclaimableBytes = *videoReclaimableBytes;
  metrics.highCopyGroupCount = *highCopyGroupCount;
  metrics.highCopyReclaimableBytes = *highCopyReclaimableBytes;
  metrics.valid = valid->toBool();
  return metrics;
}

std::expected<QByteArray, QString> documentBytes(const QJsonObject& object, const qsizetype max)
{
  const QByteArray bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
  if (bytes.size() > max)
    return std::unexpected(QStringLiteral("The database query helper frame is oversized."));
  return bytes;
}

}  // namespace

std::expected<QByteArray, QString> encodeDatabaseQueryHelperRequest(
  const DatabaseQueryHelperRequest& request)
{
  const QString operation = operationName(request.operation);
  if (operation.isEmpty() || request.databasePath.isEmpty() || request.operationId.isEmpty())
    return std::unexpected(QStringLiteral("The query helper request is incomplete."));
  if (!request.sourceDatabaseIdentity.has_value() || !request.sourceParentIdentity.has_value())
    return std::unexpected(QStringLiteral("The query helper request lacks source authorization."));
  if (request.scopes.size() > kDatabaseQueryHelperMaxScopes
      || request.excludedScopes.size() > kDatabaseQueryHelperMaxScopes
      || request.lexicalExcludedScopes.size() > kDatabaseQueryHelperMaxScopes
      || request.markedPaths.size() > kDatabaseQueryHelperMaxMarkedPaths)
    return std::unexpected(QStringLiteral("The query helper request contains too many paths."));
  if (request.lexicalExcludedScopeChunks < 0
      || request.lexicalExcludedScopeChunks > kDatabaseQueryHelperMaxLexicalExcludedScopeChunks
      || (request.lexicalExcludedScopeChunks > 0
          && (!request.lexicalExcludedScopes.isEmpty()
              || !isCacheVerificationOperation(request.operation))))
    return std::unexpected(QStringLiteral("The query helper skipped-folder chunk count is invalid."));
  if (request.maxGroups < -1 || request.maxGroups > kDatabaseQueryHelperMaxGroups
      || request.maxFiles < -1 || request.maxFiles > maxFilesForOperation(request.operation)
      || request.offsetGroups < 0 || request.groupSort < 0 || request.groupSort > 7
      || request.minimumCopies < 2 || request.searchQuery.size() > 32768)
    return std::unexpected(QStringLiteral("The query helper request contains an invalid limit."));
  if (!request.searchQuery.isEmpty() && request.operation != Operation::LoadGroups)
    return std::unexpected(QStringLiteral("Group search is only valid for load-groups requests."));
  if ((request.operation == Operation::LoadFiles || request.operation == Operation::LoadBulkFiles
       || request.operation == Operation::BuildLocationIndex
       || request.operation == Operation::VerifyDuplicateGroupPage)
      && request.group.key.isEmpty())
    return std::unexpected(QStringLiteral("The query helper request lacks a duplicate group."));
  if (request.operation == Operation::VerifyDuplicateGroupPage
      && (request.cacheRunId != 0 || request.cacheTargetGeneration != 0
          || request.cacheVerificationMode != DatabaseQueryHelperCacheVerificationMode::AutomaticSlice
          || request.cacheVerificationOrder != DatabaseQueryHelperCacheVerificationOrder::Canonical
          || request.cachePreferOldest))
    return std::unexpected(QStringLiteral("Targeted verification cannot own a manual cursor."));
  if (request.recheckChangedContent && request.operation != Operation::VerifyDuplicateGroupPage)
    return std::unexpected(QStringLiteral("Content rechecks require targeted group verification."));
  if (request.discoverGroupScopes
      && (request.operation != Operation::VerifyDuplicateGroupPage
          || request.scopes.isEmpty() || !request.scopes.contains(request.cacheScope)))
    return std::unexpected(QStringLiteral("Group scope discovery requires bounded targeted scopes."));
  if (request.verificationGeneration > static_cast<quint64>(std::numeric_limits<qint64>::max())
      || (request.verificationGeneration != 0 && request.operation != Operation::VerifyDuplicateGroupPage))
    return std::unexpected(QStringLiteral("The targeted verification generation is invalid."));
  if (request.preserveUncertainRows
      && (request.operation != Operation::VerifyCachePage
          || request.cacheVerificationMode != DatabaseQueryHelperCacheVerificationMode::AutomaticSlice))
    return std::unexpected(QStringLiteral("Passive uncertainty retention requires automatic cache verification."));
  if (isCacheVerificationOperation(request.operation)
      && (request.cacheScope.isEmpty() || request.cacheScopePathKey.isEmpty()
          || request.cacheMaxRows < 1 || request.cacheMaxRows > kDatabaseQueryHelperMaxCacheRows
          || request.cacheMaxElapsedMs < 1 || request.cacheMaxElapsedMs > 10'000
          || (request.cacheVerificationMode
                == DatabaseQueryHelperCacheVerificationMode::AutomaticSlice
              && (request.cacheMaxRows > 512 || request.cacheMaxElapsedMs > 1500))
          || request.cacheRunId < 0
          || request.cacheCursorLastAttemptMs < 0
          || request.cacheCursorLastSuccessfulMs < 0
          || request.cacheCursorFirstIndexedMs < 0
          || request.cacheOrderingLane > DatabaseQueryHelperCacheOrderingLane::Timestamped
          || request.cacheTimestampLane > DatabaseQueryHelperCacheTimestampLane::SuccessfullyVerified
          || request.cacheCursorRowId < 0))
    return std::unexpected(QStringLiteral("The cache-verification helper request is invalid."));
  if (request.operation == Operation::LoadDirectoryIssuePage)
  {
    const auto& page = request.directoryIssuePage;
    if (page.currentSessionId < 0 || page.sessionFilter < DatabaseManager::DirectoryIssueSessionFilter::Current
        || page.sessionFilter > DatabaseManager::DirectoryIssueSessionFilter::History
        || page.activityFilter < DatabaseManager::DirectoryIssueActivityFilter::Active
        || page.activityFilter > DatabaseManager::DirectoryIssueActivityFilter::All
        || page.searchText.size() > 32768 || page.scopeLocator.size() > 32768
        || page.reasonCategory < -1 || page.reasonCategory > 3
        || page.beforeLastSeenMs < 0 || page.beforeId < 0 || page.pageSize < 1
        || page.pageSize > 100 || page.enabledExcludedScopes.size() > kDatabaseQueryHelperMaxScopes)
      return std::unexpected(QStringLiteral("The directory-issue page request is invalid."));
  }
  if (request.operation == Operation::CountDirectoryIssues
      || request.operation == Operation::LoadDirectoryIssuePreview)
  {
    if (request.directoryIssueSessionId < 0
        || request.directoryIssueExcludedScopes.size() > kDatabaseQueryHelperMaxScopes)
      return std::unexpected(QStringLiteral("The directory-issue query request is invalid."));
  }
  if (request.operation == Operation::LoadDirectoryIssuePreview
      && (request.directoryIssueId <= 0 || request.directoryIssuePath.isEmpty()
          || request.directoryIssuePath.size() > 32768))
    return std::unexpected(QStringLiteral("The directory-issue preview request is invalid."));
  if (request.operation == Operation::InspectStorage
      && (request.storageLargestObjectLimit < 1
          || request.storageLargestObjectLimit > kDatabaseQueryHelperMaxStorageObjectLimit
          || request.storageRetentionBeforeSessionId < -1
          || (request.storageRetentionBeforeSessionId >= 0 && request.storageIncludeDetails)))
    return std::unexpected(QStringLiteral("The storage diagnostics request is invalid."));
  if (!request.groupsSummaryPath.isEmpty()
      && (request.operation != Operation::LoadGroups || !request.includeTotalGroupCount
          || !DuplicateQueryService::validGroupsSummaryPath(request.groupsSummaryPath)
          || request.groupsSummaryRevision > static_cast<quint64>(std::numeric_limits<qint64>::max())
          || request.committedResultsGeneration > static_cast<quint64>(std::numeric_limits<qint64>::max())))
    return std::unexpected(QStringLiteral("The group summary cache request is invalid."));
  const bool summaryPatchRequested = request.groupsSummaryPatchBaseRevision != 0
                                     || !request.groupsSummaryPatchGroupKeys.isEmpty();
  if (summaryPatchRequested
      && (request.groupsSummaryPath.isEmpty() || request.groupsSummaryPatchBaseRevision == 0
          || request.groupsSummaryPatchBaseRevision >= request.groupsSummaryRevision
          || request.groupsSummaryPatchGroupKeys.isEmpty()
          || request.groupsSummaryPatchGroupKeys.size() > kDatabaseQueryHelperMaxSummaryPatchGroups
          || std::ranges::any_of(request.groupsSummaryPatchGroupKeys, [](const QString& key) {
               return !parseGroupKey(key).has_value();
             })))
    return std::unexpected(QStringLiteral("The group summary patch request is invalid."));
  QJsonObject object{{QStringLiteral("version"), kDatabaseQueryHelperProtocolVersion},
                    {QStringLiteral("operation"), operation},
                    {QStringLiteral("databasePath"), QDir::cleanPath(request.databasePath)},
                    {QStringLiteral("scopes"), encodeStrings(request.scopes)},
                    {QStringLiteral("excludedScopes"), encodeStrings(request.excludedScopes)},
                    {QStringLiteral("lexicalExcludedScopes"),
                     encodeStrings(request.lexicalExcludedScopes)},
                    {QStringLiteral("mediaMode"), integer(static_cast<int>(request.mediaMode))},
                    {QStringLiteral("maxGroups"), integer(request.maxGroups)},
                    {QStringLiteral("offsetGroups"), integer(request.offsetGroups)},
                    {QStringLiteral("groupSort"), integer(request.groupSort)},
                    {QStringLiteral("minimumCopies"), integer(request.minimumCopies)},
                    {QStringLiteral("includeTotalGroupCount"), request.includeTotalGroupCount},
                    {QStringLiteral("maxFiles"), integer(request.maxFiles)},
                    {QStringLiteral("operationId"), request.operationId},
                    {QStringLiteral("dataEpoch"), integer(static_cast<qint64>(request.dataEpoch))},
                    {QStringLiteral("sourceDatabaseIdentity"), encodeIdentity(*request.sourceDatabaseIdentity)},
                    {QStringLiteral("sourceParentIdentity"), encodeIdentity(*request.sourceParentIdentity)}};
  if (!request.searchQuery.isEmpty())
    object.insert(QStringLiteral("searchQuery"), request.searchQuery);
  if (request.lexicalExcludedScopeChunks > 0)
  {
    object.insert(QStringLiteral("lexicalExcludedScopeChunks"),
                  integer(request.lexicalExcludedScopeChunks));
  }
  if (!request.groupsSummaryPath.isEmpty())
  {
    object.insert(QStringLiteral("groupsSummaryPath"), request.groupsSummaryPath);
    object.insert(QStringLiteral("groupsSummaryRevision"), integer(static_cast<qint64>(request.groupsSummaryRevision)));
    object.insert(QStringLiteral("committedResultsGeneration"), integer(static_cast<qint64>(request.committedResultsGeneration)));
    if (summaryPatchRequested)
    {
      object.insert(QStringLiteral("groupsSummaryPatchBaseRevision"),
                    integer(static_cast<qint64>(request.groupsSummaryPatchBaseRevision)));
      object.insert(QStringLiteral("groupsSummaryPatchGroupKeys"),
                    encodeStrings(request.groupsSummaryPatchGroupKeys));
    }
  }
  if (request.operation == Operation::LoadFiles || request.operation == Operation::LoadBulkFiles
      || request.operation == Operation::BuildLocationIndex
       || request.operation == Operation::VerifyDuplicateGroupPage)
    object.insert(QStringLiteral("group"), encodeGroup(request.group));
  if (request.operation == Operation::BuildLocationIndex)
    object.insert(QStringLiteral("markedPaths"), encodeStrings(request.markedPaths));
  if (isCacheVerificationOperation(request.operation))
  {
    object.insert(QStringLiteral("cacheScope"), request.cacheScope);
    object.insert(QStringLiteral("cacheScopePathKey"),
                  QString::fromLatin1(request.cacheScopePathKey.toBase64()));
    object.insert(QStringLiteral("cacheCursorPathKey"),
                  QString::fromLatin1(request.cacheCursorPathKey.toBase64()));
    object.insert(QStringLiteral("cacheCursorRowId"), integer(request.cacheCursorRowId));
    object.insert(QStringLiteral("cacheCursorLastAttemptMs"),
                  integer(request.cacheCursorLastAttemptMs));
    object.insert(QStringLiteral("cacheCursorLastSuccessfulMs"),
                  integer(request.cacheCursorLastSuccessfulMs));
    object.insert(QStringLiteral("cacheCursorFirstIndexedMs"),
                  integer(request.cacheCursorFirstIndexedMs));
    object.insert(QStringLiteral("cacheMaxRows"), integer(request.cacheMaxRows));
    object.insert(QStringLiteral("cacheMaxElapsedMs"), integer(request.cacheMaxElapsedMs));
    object.insert(QStringLiteral("cacheVerificationMode"),
                  integer(static_cast<int>(request.cacheVerificationMode)));
    object.insert(QStringLiteral("cacheVerificationOrder"),
                  integer(static_cast<int>(request.cacheVerificationOrder)));
    object.insert(QStringLiteral("cacheOrderingLane"),
                  integer(static_cast<int>(request.cacheOrderingLane)));
    object.insert(QStringLiteral("cacheTimestampLane"),
                  integer(static_cast<int>(request.cacheTimestampLane)));
    object.insert(QStringLiteral("cacheRunId"), integer(request.cacheRunId));
    object.insert(QStringLiteral("cacheTargetGeneration"),
                  integer(static_cast<qint64>(request.cacheTargetGeneration)));
    object.insert(QStringLiteral("cachePreferOldest"), request.cachePreferOldest);
    object.insert(QStringLiteral("recheckChangedContent"), request.recheckChangedContent);
    if (request.operation == Operation::VerifyDuplicateGroupPage)
    {
      object.insert(QStringLiteral("verificationGeneration"),
                    integer(static_cast<qint64>(request.verificationGeneration)));
      object.insert(QStringLiteral("discoverGroupScopes"), request.discoverGroupScopes);
    }
    object.insert(QStringLiteral("preserveUncertainRows"), request.preserveUncertainRows);
  }
  if (request.operation == Operation::LoadDirectoryIssuePage)
    object.insert(QStringLiteral("directoryIssuePage"), encodeDirectoryIssuePageRequest(request.directoryIssuePage));
  if (request.operation == Operation::CountDirectoryIssues
      || request.operation == Operation::LoadDirectoryIssuePreview)
  {
    object.insert(QStringLiteral("directoryIssueSessionId"), integer(request.directoryIssueSessionId));
    object.insert(QStringLiteral("directoryIssueExcludedScopes"), encodeStrings(request.directoryIssueExcludedScopes));
    if (request.operation == Operation::CountDirectoryIssues
        && !request.directoryIssueIncludeHistory)
    {
      object.insert(QStringLiteral("directoryIssueIncludeHistory"), false);
    }
  }
  if (request.operation == Operation::LoadDirectoryIssuePreview)
  {
    object.insert(QStringLiteral("directoryIssueId"), integer(request.directoryIssueId));
    object.insert(QStringLiteral("directoryIssuePath"), request.directoryIssuePath);
  }
  if (request.operation == Operation::InspectStorage)
  {
    object.insert(QStringLiteral("storageLargestObjectLimit"), integer(request.storageLargestObjectLimit));
    object.insert(QStringLiteral("storageIncludeDetails"), request.storageIncludeDetails);
    object.insert(QStringLiteral("storageRetentionBeforeSessionId"),
                  integer(request.storageRetentionBeforeSessionId));
  }
  return documentBytes(object, kDatabaseQueryHelperMaxRequestBytes);
}

std::expected<DatabaseQueryHelperRequest, QString> decodeDatabaseQueryHelperRequest(
  const QByteArray& json)
{
  auto parsed = parseObject(json, kDatabaseQueryHelperMaxRequestBytes);
  if (!parsed)
    return std::unexpected(parsed.error());
  if (auto fields = rejectUnknown(
        *parsed,
        {QStringLiteral("version"), QStringLiteral("operation"), QStringLiteral("databasePath"),
         QStringLiteral("scopes"), QStringLiteral("excludedScopes"),
         QStringLiteral("lexicalExcludedScopes"), QStringLiteral("lexicalExcludedScopeChunks"),
         QStringLiteral("mediaMode"),
         QStringLiteral("maxGroups"), QStringLiteral("offsetGroups"), QStringLiteral("groupSort"),
         QStringLiteral("minimumCopies"), QStringLiteral("searchQuery"),
         QStringLiteral("includeTotalGroupCount"), QStringLiteral("groupsSummaryPath"),
         QStringLiteral("groupsSummaryRevision"), QStringLiteral("committedResultsGeneration"),
         QStringLiteral("groupsSummaryPatchBaseRevision"), QStringLiteral("groupsSummaryPatchGroupKeys"),
         QStringLiteral("maxFiles"), QStringLiteral("group"),
         QStringLiteral("markedPaths"), QStringLiteral("operationId"), QStringLiteral("dataEpoch"),
         QStringLiteral("sourceDatabaseIdentity"), QStringLiteral("sourceParentIdentity"),
         QStringLiteral("cacheScope"), QStringLiteral("cacheScopePathKey"),
          QStringLiteral("cacheCursorPathKey"), QStringLiteral("cacheCursorRowId"),
          QStringLiteral("cacheCursorLastAttemptMs"),
          QStringLiteral("cacheCursorLastSuccessfulMs"),
          QStringLiteral("cacheCursorFirstIndexedMs"),
          QStringLiteral("cacheMaxRows"), QStringLiteral("cacheMaxElapsedMs"),
          QStringLiteral("cacheVerificationMode"), QStringLiteral("cacheVerificationOrder"),
         QStringLiteral("cacheOrderingLane"), QStringLiteral("cacheTimestampLane"),
         QStringLiteral("cacheRunId"), QStringLiteral("cacheTargetGeneration"),
          QStringLiteral("cachePreferOldest"), QStringLiteral("recheckChangedContent"),
          QStringLiteral("verificationGeneration"),
          QStringLiteral("discoverGroupScopes"),
          QStringLiteral("preserveUncertainRows"),
          QStringLiteral("directoryIssuePage"),
         QStringLiteral("directoryIssueId"), QStringLiteral("directoryIssuePath"),
         QStringLiteral("directoryIssueSessionId"),
         QStringLiteral("directoryIssueExcludedScopes"),
         QStringLiteral("directoryIssueIncludeHistory"),
         QStringLiteral("storageLargestObjectLimit"), QStringLiteral("storageIncludeDetails"),
         QStringLiteral("storageRetentionBeforeSessionId")});
      !fields)
    return std::unexpected(fields.error());
  const auto version = parsed->constFind(QStringLiteral("version"));
  if (version == parsed->constEnd() || !version->isDouble()
      || version->toInt() != kDatabaseQueryHelperProtocolVersion)
    return std::unexpected(QStringLiteral("Unsupported database query helper protocol version."));
  const auto operationValue = parseString(*parsed, QStringLiteral("operation"), false);
  const auto operation = operationValue ? parseOperation(*operationValue)
                                        : std::expected<Operation, QString>(std::unexpected(operationValue.error()));
  const auto path = parseString(*parsed, QStringLiteral("databasePath"), false);
  const auto operationId = parseString(*parsed, QStringLiteral("operationId"), false);
  const auto scopes = decodeStrings(*parsed, QStringLiteral("scopes"), kDatabaseQueryHelperMaxScopes);
  const auto excluded = decodeStrings(*parsed, QStringLiteral("excludedScopes"), kDatabaseQueryHelperMaxScopes);
  const auto lexicalExcluded = decodeStrings(
    *parsed, QStringLiteral("lexicalExcludedScopes"), kDatabaseQueryHelperMaxScopes);
  const auto lexicalExcludedChunks = parseInteger(
    *parsed, QStringLiteral("lexicalExcludedScopeChunks"), false);
  const auto maxGroups = parseInteger(*parsed, QStringLiteral("maxGroups"), true);
  const auto offset = parseInteger(*parsed, QStringLiteral("offsetGroups"), true);
  const auto sort = parseInteger(*parsed, QStringLiteral("groupSort"), true);
  const auto minimumCopies = parseInteger(*parsed, QStringLiteral("minimumCopies"), true);
  const auto maxFiles = parseInteger(*parsed, QStringLiteral("maxFiles"), true);
  const auto epoch = parseInteger(*parsed, QStringLiteral("dataEpoch"), true);
  const auto media = parseInteger(*parsed, QStringLiteral("mediaMode"), true);
  const auto include = parsed->constFind(QStringLiteral("includeTotalGroupCount"));
  const auto source = decodeIdentity(parsed->value(QStringLiteral("sourceDatabaseIdentity")), QStringLiteral("source database"));
  const auto parent = decodeIdentity(parsed->value(QStringLiteral("sourceParentIdentity")), QStringLiteral("source parent"));
  if (!operation || !path || !operationId || !scopes || !excluded || !lexicalExcluded
      || !lexicalExcludedChunks || !maxGroups || !offset || !sort
      || !minimumCopies || !maxFiles || !epoch || !media || include == parsed->constEnd() || !include->isBool()
      || !source || !parent || *maxGroups < -1 || *maxGroups > kDatabaseQueryHelperMaxGroups
      || *maxFiles < -1 || *maxFiles > maxFilesForOperation(*operation) || *offset < 0 || *sort < 0
      || *sort > 7 || *media < 0 || *media > 2 || *epoch < 0
      || *lexicalExcludedChunks < 0
      || *lexicalExcludedChunks > kDatabaseQueryHelperMaxLexicalExcludedScopeChunks
      || (*lexicalExcludedChunks > 0
          && (!lexicalExcluded->isEmpty() || !isCacheVerificationOperation(*operation)))
      || *minimumCopies < 2 || *minimumCopies > std::numeric_limits<int>::max())
    return std::unexpected(QStringLiteral("The query helper request contains invalid fields."));
  const QFileInfo databaseInfo(*path);
  if (!databaseInfo.isAbsolute())
    return std::unexpected(QStringLiteral("The query helper database path must be absolute."));
  DatabaseQueryHelperRequest result;
  result.operation = *operation;
  const auto verificationGeneration = parseInteger(*parsed, QStringLiteral("verificationGeneration"), false);
  if (!verificationGeneration || *verificationGeneration < 0
      || (*verificationGeneration != 0 && result.operation != Operation::VerifyDuplicateGroupPage))
    return std::unexpected(QStringLiteral("The targeted verification generation is invalid."));
  result.verificationGeneration = static_cast<quint64>(*verificationGeneration);
  if (parsed->contains(QStringLiteral("recheckChangedContent"))
      && (!parsed->value(QStringLiteral("recheckChangedContent")).isBool()
          || (parsed->value(QStringLiteral("recheckChangedContent")).toBool()
              && result.operation != Operation::VerifyDuplicateGroupPage)))
    return std::unexpected(QStringLiteral("Content rechecks require targeted group verification."));
  if (parsed->contains(QStringLiteral("preserveUncertainRows"))
      && (!parsed->value(QStringLiteral("preserveUncertainRows")).isBool()
          || (parsed->value(QStringLiteral("preserveUncertainRows")).toBool()
              && result.operation != Operation::VerifyCachePage)))
    return std::unexpected(QStringLiteral("Passive uncertainty retention requires automatic cache verification."));
  result.databasePath = QDir::cleanPath(*path);
  result.operationId = *operationId;
  result.scopes = *scopes;
  result.excludedScopes = *excluded;
  result.lexicalExcludedScopes = *lexicalExcluded;
  result.lexicalExcludedScopeChunks = static_cast<int>(*lexicalExcludedChunks);
  result.mediaMode = static_cast<MediaMode>(*media);
  result.maxGroups = static_cast<int>(*maxGroups);
  result.offsetGroups = static_cast<int>(*offset);
  result.groupSort = static_cast<int>(*sort);
  result.minimumCopies = static_cast<int>(*minimumCopies);
  if (parsed->contains(QStringLiteral("searchQuery")))
  {
    const auto searchQuery = parseString(*parsed, QStringLiteral("searchQuery"), true);
    if (!searchQuery || searchQuery->size() > 32768
        || (!searchQuery->isEmpty() && result.operation != Operation::LoadGroups))
      return std::unexpected(QStringLiteral("The group search query is invalid."));
    result.searchQuery = *searchQuery;
  }
  result.includeTotalGroupCount = include->toBool();
  result.maxFiles = static_cast<int>(*maxFiles);
  result.dataEpoch = static_cast<quint64>(*epoch);
  result.sourceDatabaseIdentity = *source;
  result.sourceParentIdentity = *parent;
  if (parsed->contains(QStringLiteral("discoverGroupScopes")))
  {
    const auto discovery = parsed->value(QStringLiteral("discoverGroupScopes"));
    if (!discovery.isBool() || result.operation != Operation::VerifyDuplicateGroupPage)
      return std::unexpected(QStringLiteral("The group scope discovery flag is invalid."));
    result.discoverGroupScopes = discovery.toBool();
  }
  if (parsed->contains(QStringLiteral("groupsSummaryPath")))
  {
    const auto summaryPath = parseString(*parsed, QStringLiteral("groupsSummaryPath"), false);
    const auto revision = parseInteger(*parsed, QStringLiteral("groupsSummaryRevision"), true);
    const auto committed = parseInteger(*parsed, QStringLiteral("committedResultsGeneration"), false);
    if (!summaryPath || !revision || !committed || *revision < 0 || *committed < 0 || result.operation != Operation::LoadGroups
        || !result.includeTotalGroupCount || !DuplicateQueryService::validGroupsSummaryPath(*summaryPath))
      return std::unexpected(QStringLiteral("The group summary cache request is invalid."));
    result.groupsSummaryPath = *summaryPath;
    result.groupsSummaryRevision = static_cast<quint64>(*revision);
    result.committedResultsGeneration = static_cast<quint64>(*committed);
    if (parsed->contains(QStringLiteral("groupsSummaryPatchBaseRevision"))
        || parsed->contains(QStringLiteral("groupsSummaryPatchGroupKeys")))
    {
      const auto base = parseInteger(*parsed, QStringLiteral("groupsSummaryPatchBaseRevision"), true);
      const auto keys = decodeStrings(*parsed, QStringLiteral("groupsSummaryPatchGroupKeys"),
                                      kDatabaseQueryHelperMaxSummaryPatchGroups);
      if (!base || !keys || *base <= 0
          || static_cast<quint64>(*base) >= result.groupsSummaryRevision || keys->isEmpty()
          || std::ranges::any_of(*keys, [](const QString& key) {
               return !parseGroupKey(key).has_value();
             }))
        return std::unexpected(QStringLiteral("The group summary patch request is invalid."));
      result.groupsSummaryPatchBaseRevision = static_cast<quint64>(*base);
      result.groupsSummaryPatchGroupKeys = *keys;
    }
  }
  else if (parsed->contains(QStringLiteral("groupsSummaryPatchBaseRevision"))
           || parsed->contains(QStringLiteral("groupsSummaryPatchGroupKeys")))
    return std::unexpected(QStringLiteral("The group summary patch request is invalid."));

  if (result.operation == Operation::LoadFiles || result.operation == Operation::LoadBulkFiles
      || result.operation == Operation::BuildLocationIndex
      || result.operation == Operation::VerifyDuplicateGroupPage)
  {
    const auto groupValue = parsed->constFind(QStringLiteral("group"));
    if (groupValue == parsed->constEnd())
      return std::unexpected(QStringLiteral("The query helper request lacks a group."));
    auto group = decodeGroup(*groupValue);
    if (!group)
      return std::unexpected(group.error());
    result.group = *group;
  }
  if (result.operation == Operation::BuildLocationIndex)
  {
    auto marked = decodeStrings(*parsed, QStringLiteral("markedPaths"), kDatabaseQueryHelperMaxMarkedPaths);
    if (!marked)
      return std::unexpected(marked.error());
    result.markedPaths = *marked;
  }
  if (isCacheVerificationOperation(result.operation))
  {
    const auto scope = parseString(*parsed, QStringLiteral("cacheScope"), false);
    const auto scopeKey = parseString(*parsed, QStringLiteral("cacheScopePathKey"), false);
    const auto cursorKey = parseString(*parsed, QStringLiteral("cacheCursorPathKey"), true);
    const auto cursorRow = parseInteger(*parsed, QStringLiteral("cacheCursorRowId"), true);
    const auto cursorLastAttempt = parseInteger(
      *parsed, QStringLiteral("cacheCursorLastAttemptMs"), false);
    const auto cursorLastSuccessful = parseInteger(
      *parsed, QStringLiteral("cacheCursorLastSuccessfulMs"), false);
    const auto cursorFirstIndexed = parseInteger(
      *parsed, QStringLiteral("cacheCursorFirstIndexedMs"), false);
    const auto maxRows = parseInteger(*parsed, QStringLiteral("cacheMaxRows"), true);
    const auto maxElapsed = parseInteger(*parsed, QStringLiteral("cacheMaxElapsedMs"), true);
    const auto verificationMode = parseInteger(
      *parsed, QStringLiteral("cacheVerificationMode"), false);
    const auto verificationOrder = parseInteger(
      *parsed, QStringLiteral("cacheVerificationOrder"), false);
    const auto orderingLane = parseInteger(
      *parsed, QStringLiteral("cacheOrderingLane"), false);
    const auto timestampLane = parseInteger(
      *parsed, QStringLiteral("cacheTimestampLane"), false);
    const auto runId = parseInteger(*parsed, QStringLiteral("cacheRunId"), false);
    const auto targetGeneration = parseInteger(
      *parsed, QStringLiteral("cacheTargetGeneration"), false);
    const auto preferOldest = parsed->constFind(QStringLiteral("cachePreferOldest"));
    const auto recheck = parsed->constFind(QStringLiteral("recheckChangedContent"));
    const auto preserve = parsed->constFind(QStringLiteral("preserveUncertainRows"));
    if (!scope || !scopeKey || !cursorKey || !cursorRow || !maxRows || !maxElapsed
        || !verificationMode || !verificationOrder || !runId || !targetGeneration
        || *cursorRow < 0 || *maxRows < 1 || *maxRows > kDatabaseQueryHelperMaxCacheRows
        || *maxElapsed < 1 || *maxElapsed > 10'000 || *verificationMode < 0
        || *verificationMode > static_cast<qint64>(DatabaseQueryHelperCacheVerificationMode::ManualFull)
        || *verificationOrder < 0
        || *verificationOrder > static_cast<qint64>(DatabaseQueryHelperCacheVerificationOrder::OldestFirst)
        || *runId < 0 || *targetGeneration < 0
        || (cursorLastAttempt && *cursorLastAttempt < 0)
        || (cursorLastSuccessful && *cursorLastSuccessful < 0)
        || (cursorFirstIndexed && *cursorFirstIndexed < 0)
        || (orderingLane && (*orderingLane < 0 || *orderingLane > static_cast<qint64>(
          DatabaseQueryHelperCacheOrderingLane::Timestamped)))
        || (timestampLane && (*timestampLane < 0 || *timestampLane > static_cast<qint64>(
          DatabaseQueryHelperCacheTimestampLane::SuccessfullyVerified)))
        || (preferOldest != parsed->constEnd() && !preferOldest->isBool())
        || recheck == parsed->constEnd() || !recheck->isBool()
        || preserve == parsed->constEnd() || !preserve->isBool()
        || (*verificationMode == static_cast<qint64>(DatabaseQueryHelperCacheVerificationMode::AutomaticSlice)
            && (*maxRows > 512 || *maxElapsed > 1500)))
      return std::unexpected(QStringLiteral("The cache-verification helper request has invalid fields."));
    result.cacheScope = *scope;
    if (result.discoverGroupScopes
        && (result.scopes.isEmpty() || !result.scopes.contains(result.cacheScope)))
      return std::unexpected(QStringLiteral("Group scope discovery requires bounded targeted scopes."));
    result.cacheScopePathKey = QByteArray::fromBase64(scopeKey->toLatin1());
    result.cacheCursorPathKey = QByteArray::fromBase64(cursorKey->toLatin1());
    result.cacheCursorRowId = *cursorRow;
    result.cacheCursorLastAttemptMs = cursorLastAttempt.value_or(0);
    result.cacheCursorLastSuccessfulMs = cursorLastSuccessful.value_or(0);
    result.cacheCursorFirstIndexedMs = cursorFirstIndexed.value_or(0);
    result.cacheMaxRows = static_cast<int>(*maxRows);
    result.cacheMaxElapsedMs = *maxElapsed;
    result.cacheVerificationMode = static_cast<DatabaseQueryHelperCacheVerificationMode>(*verificationMode);
    result.cacheVerificationOrder = static_cast<DatabaseQueryHelperCacheVerificationOrder>(*verificationOrder);
    result.cacheOrderingLane = static_cast<DatabaseQueryHelperCacheOrderingLane>(
      orderingLane.value_or(static_cast<qint64>(DatabaseQueryHelperCacheOrderingLane::Untracked)));
    result.cacheTimestampLane = static_cast<DatabaseQueryHelperCacheTimestampLane>(
      timestampLane.value_or(static_cast<qint64>(DatabaseQueryHelperCacheTimestampLane::NeverSuccessfullyVerified)));
    result.cacheRunId = *runId;
    result.cacheTargetGeneration = static_cast<quint64>(*targetGeneration);
    result.cachePreferOldest = preferOldest != parsed->constEnd() && preferOldest->toBool();
    result.recheckChangedContent = recheck->toBool();
    result.preserveUncertainRows = preserve->toBool();
    if (result.preserveUncertainRows
        && (result.operation != Operation::VerifyCachePage
            || result.cacheVerificationMode != DatabaseQueryHelperCacheVerificationMode::AutomaticSlice))
      return std::unexpected(QStringLiteral("Passive uncertainty retention requires automatic cache verification."));
    if (result.recheckChangedContent && result.operation != Operation::VerifyDuplicateGroupPage)
      return std::unexpected(QStringLiteral("Content rechecks require targeted group verification."));
    if (result.operation == Operation::VerifyDuplicateGroupPage
        && (result.cacheRunId != 0 || result.cacheTargetGeneration != 0
            || result.cacheVerificationMode != DatabaseQueryHelperCacheVerificationMode::AutomaticSlice
            || result.cacheVerificationOrder != DatabaseQueryHelperCacheVerificationOrder::Canonical
            || result.cachePreferOldest))
      return std::unexpected(QStringLiteral("Targeted verification cannot own a manual cursor."));
    if (result.cacheScopePathKey.isEmpty())
      return std::unexpected(QStringLiteral("The cache-verification scope key is empty."));
  }
  if (result.operation == Operation::LoadDirectoryIssuePage)
  {
    const auto page = decodeDirectoryIssuePageRequest(
      parsed->value(QStringLiteral("directoryIssuePage")));
    if (!page)
      return std::unexpected(page.error());
    result.directoryIssuePage = *page;
  }
  if (result.operation == Operation::CountDirectoryIssues
      || result.operation == Operation::LoadDirectoryIssuePreview)
  {
    const auto session = parseInteger(
      *parsed, QStringLiteral("directoryIssueSessionId"), true);
    const auto exclusions = decodeStrings(
      *parsed, QStringLiteral("directoryIssueExcludedScopes"), kDatabaseQueryHelperMaxScopes);
    if (!session || !exclusions || *session < 0)
      return std::unexpected(QStringLiteral("The directory-issue query request is invalid."));
    result.directoryIssueSessionId = *session;
    result.directoryIssueExcludedScopes = *exclusions;
    const auto includeHistory = parsed->constFind(QStringLiteral("directoryIssueIncludeHistory"));
    if (includeHistory != parsed->constEnd() && !includeHistory->isBool())
      return std::unexpected(QStringLiteral("The directory-issue history option is invalid."));
    result.directoryIssueIncludeHistory =
      includeHistory == parsed->constEnd() || includeHistory->toBool();
  }
  if (result.operation == Operation::LoadDirectoryIssuePreview)
  {
    const auto issueId = parseInteger(*parsed, QStringLiteral("directoryIssueId"), true);
    const auto issuePath = parseString(*parsed, QStringLiteral("directoryIssuePath"), false);
    if (!issueId || !issuePath || *issueId <= 0 || issuePath->size() > 32768)
      return std::unexpected(QStringLiteral("The directory-issue preview request is invalid."));
    result.directoryIssueId = *issueId;
    result.directoryIssuePath = *issuePath;
  }
  if (result.operation == Operation::InspectStorage)
  {
    const auto limit = parseInteger(
      *parsed, QStringLiteral("storageLargestObjectLimit"), true);
    if (!limit || *limit < 1 || *limit > kDatabaseQueryHelperMaxStorageObjectLimit)
      return std::unexpected(QStringLiteral("The storage diagnostics request is invalid."));
    result.storageLargestObjectLimit = static_cast<int>(*limit);
    const auto details = parsed->constFind(QStringLiteral("storageIncludeDetails"));
    if (details != parsed->constEnd())
    {
      if (!details->isBool())
        return std::unexpected(QStringLiteral("The storage analysis mode is invalid."));
      result.storageIncludeDetails = details->toBool();
    }
    if (parsed->contains(QStringLiteral("storageRetentionBeforeSessionId")))
    {
      const auto before = parseInteger(
        *parsed, QStringLiteral("storageRetentionBeforeSessionId"), true);
      if (!before || *before < -1 || (*before >= 0 && result.storageIncludeDetails))
        return std::unexpected(QStringLiteral("The retained-scan inspection request is invalid."));
      result.storageRetentionBeforeSessionId = *before;
    }
  }
  return result;
}

std::expected<QByteArray, QString> encodeDatabaseQueryHelperLexicalExcludedChunk(
  const DatabaseQueryHelperLexicalExcludedChunk& chunk)
{
  if (chunk.operationId.isEmpty() || chunk.sequence < 0
      || chunk.sequence >= kDatabaseQueryHelperMaxLexicalExcludedScopeChunks
      || chunk.scopes.isEmpty() || chunk.scopes.size() > kDatabaseQueryHelperMaxScopes)
    return std::unexpected(QStringLiteral("The skipped-folder continuation chunk is invalid."));
  const QJsonObject object{
    {QStringLiteral("version"), kDatabaseQueryHelperProtocolVersion},
    {QStringLiteral("type"), QStringLiteral("lexical-excluded-scopes-chunk")},
    {QStringLiteral("operationId"), chunk.operationId},
    {QStringLiteral("sequence"), integer(chunk.sequence)},
    {QStringLiteral("finalChunk"), chunk.finalChunk},
    {QStringLiteral("scopes"), encodeStrings(chunk.scopes)}};
  return documentBytes(object, kDatabaseQueryHelperMaxRequestBytes);
}

std::expected<DatabaseQueryHelperLexicalExcludedChunk, QString>
decodeDatabaseQueryHelperLexicalExcludedChunk(const QByteArray& json)
{
  auto parsed = parseObject(json, kDatabaseQueryHelperMaxRequestBytes);
  if (!parsed)
    return std::unexpected(parsed.error());
  if (auto fields = rejectUnknown(
        *parsed,
        {QStringLiteral("version"), QStringLiteral("type"), QStringLiteral("operationId"),
         QStringLiteral("sequence"), QStringLiteral("finalChunk"), QStringLiteral("scopes")});
      !fields)
    return std::unexpected(fields.error());
  const auto version = parsed->constFind(QStringLiteral("version"));
  if (version == parsed->constEnd() || !version->isDouble()
      || version->toInt() != kDatabaseQueryHelperProtocolVersion)
    return std::unexpected(QStringLiteral("Unsupported database query helper protocol version."));
  const auto type = parseString(*parsed, QStringLiteral("type"), false);
  const auto operationId = parseString(*parsed, QStringLiteral("operationId"), false);
  const auto sequence = parseInteger(*parsed, QStringLiteral("sequence"), true);
  const auto finalChunk = parsed->constFind(QStringLiteral("finalChunk"));
  const auto scopes = decodeStrings(*parsed, QStringLiteral("scopes"), kDatabaseQueryHelperMaxScopes);
  if (!type || *type != QStringLiteral("lexical-excluded-scopes-chunk") || !operationId
      || !sequence || *sequence < 0
      || *sequence >= kDatabaseQueryHelperMaxLexicalExcludedScopeChunks
      || finalChunk == parsed->constEnd() || !finalChunk->isBool()
      || !scopes || scopes->isEmpty())
    return std::unexpected(QStringLiteral("The skipped-folder continuation chunk has invalid fields."));
  DatabaseQueryHelperLexicalExcludedChunk chunk;
  chunk.operationId = *operationId;
  chunk.sequence = static_cast<int>(*sequence);
  chunk.finalChunk = finalChunk->toBool();
  chunk.scopes = *scopes;
  return chunk;
}

std::expected<QVector<QByteArray>, QString> encodeDatabaseQueryHelperRequestFrames(
  const DatabaseQueryHelperRequest& request)
{
  if (request.lexicalExcludedScopeChunks != 0)
    return std::unexpected(QStringLiteral("The query helper request has pre-populated chunk metadata."));
  if (request.lexicalExcludedScopes.size() > kDatabaseQueryHelperMaxLexicalExcludedScopes)
    return std::unexpected(QStringLiteral("The query helper request contains too many skipped folders."));
  if (request.lexicalExcludedScopes.size() <= kDatabaseQueryHelperMaxScopes)
  {
    auto single = encodeDatabaseQueryHelperRequest(request);
    if (single)
      return QVector<QByteArray>{std::move(*single)};
    if (!isCacheVerificationOperation(request.operation) || request.lexicalExcludedScopes.isEmpty()
        || single.error() != QStringLiteral("The database query helper frame is oversized."))
      return std::unexpected(single.error());
  }
  if (!isCacheVerificationOperation(request.operation))
    return std::unexpected(QStringLiteral("The query helper request contains too many paths."));

  QVector<QStringList> chunkLists;
  qsizetype offset = 0;
  const qsizetype total = request.lexicalExcludedScopes.size();
  while (offset < total)
  {
    if (chunkLists.size() >= kDatabaseQueryHelperMaxLexicalExcludedScopeChunks)
      return std::unexpected(QStringLiteral("The query helper request requires too many skipped-folder chunks."));
    qsizetype count = qMin<qsizetype>(kDatabaseQueryHelperMaxScopes, total - offset);
    while (count > 0)
    {
      DatabaseQueryHelperLexicalExcludedChunk probe;
      probe.operationId = request.operationId;
      probe.sequence = static_cast<int>(chunkLists.size());
      probe.finalChunk = (offset + count >= total);
      probe.scopes = request.lexicalExcludedScopes.mid(offset, count);
      const auto encodedProbe = encodeDatabaseQueryHelperLexicalExcludedChunk(probe);
      if (encodedProbe)
      {
        chunkLists.push_back(std::move(probe.scopes));
        offset += count;
        break;
      }
      if (encodedProbe.error() != QStringLiteral("The database query helper frame is oversized."))
        return std::unexpected(encodedProbe.error());
      if (count == 1)
        return std::unexpected(QStringLiteral("A skipped-folder entry exceeds the query helper frame limit."));
      count /= 2;
    }
  }

  QVector<QByteArray> frames;
  frames.reserve(chunkLists.size() + 1);
  DatabaseQueryHelperRequest header = request;
  header.lexicalExcludedScopes.clear();
  header.lexicalExcludedScopeChunks = static_cast<int>(chunkLists.size());
  auto headerFrame = encodeDatabaseQueryHelperRequest(header);
  if (!headerFrame)
    return std::unexpected(headerFrame.error());
  frames.push_back(std::move(*headerFrame));
  for (qsizetype index = 0; index < chunkLists.size(); ++index)
  {
    DatabaseQueryHelperLexicalExcludedChunk chunk;
    chunk.operationId = request.operationId;
    chunk.sequence = static_cast<int>(index);
    chunk.finalChunk = (index + 1 == chunkLists.size());
    chunk.scopes = std::move(chunkLists[index]);
    auto encodedChunk = encodeDatabaseQueryHelperLexicalExcludedChunk(chunk);
    if (!encodedChunk)
      return std::unexpected(encodedChunk.error());
    frames.push_back(std::move(*encodedChunk));
  }
  return frames;
}

std::expected<QByteArray, QString> encodeDatabaseQueryHelperEvent(
  const DatabaseQueryHelperEvent& event)
{
  const QString operation = operationName(event.operation);
  const QString type = eventTypeName(event.type);
  if (operation.isEmpty() || type.isEmpty() || event.sequence < 0)
    return std::unexpected(QStringLiteral("The query helper event is incomplete."));
  // Keep the producer-side contract as strict as the decoder.  In particular,
  // LoadBulkFiles may carry one overflow sentinel, while every other file
  // operation remains bounded at the actionable limit.  Without this check a
  // future helper/resolver could serialize an oversized file chunk successfully
  // and rely on the receiver to reject it only after doing unnecessary work.
  if (event.files.size() > maxFilesForOperation(event.operation))
    return std::unexpected(QStringLiteral("The query helper file chunk is invalid."));
  if (event.groupMemberScopes.size() > kDatabaseQueryHelperMaxScopes
      || (!event.groupScopeDiscoveryComplete && !event.groupMemberScopes.isEmpty())
      || (event.groupScopeDiscoveryComplete
          && (event.operation != Operation::VerifyDuplicateGroupPage
              || event.type != EventType::Result || !event.success || event.cancelled)))
    return std::unexpected(QStringLiteral("The group scope discovery result is invalid."));
  for (const QString& scope : event.groupMemberScopes)
    if (scope.isEmpty() || scope.size() > 32768)
      return std::unexpected(QStringLiteral("A discovered group scope is invalid."));
  if (event.totalGroupCount < 0 || event.matchingGroupCount < 0
      || event.matchingGroupCount > event.totalGroupCount)
    return std::unexpected(QStringLiteral("The query helper group counts are invalid."));
  if (event.overviewMetrics.valid)
  {
    if (event.operation != Operation::LoadGroups || event.type != EventType::Result
        || event.overviewMetrics.totalGroupCount < 0
        || event.overviewMetrics.totalReclaimableBytes < 0
        || event.overviewMetrics.photoGroupCount < 0
        || event.overviewMetrics.photoReclaimableBytes < 0
        || event.overviewMetrics.videoGroupCount < 0
        || event.overviewMetrics.videoReclaimableBytes < 0
        || event.overviewMetrics.highCopyGroupCount < 0
        || event.overviewMetrics.highCopyReclaimableBytes < 0
        || event.overviewMetrics.photoGroupCount > event.overviewMetrics.totalGroupCount
        || event.overviewMetrics.videoGroupCount > event.overviewMetrics.totalGroupCount
        || event.overviewMetrics.highCopyGroupCount > event.overviewMetrics.totalGroupCount)
      return std::unexpected(QStringLiteral("The query helper overview metrics are invalid."));
  }
  if (event.operation == Operation::InspectStorage && event.type == EventType::Result
      && event.storageDiagnostics.largestObjects.size()
           > kDatabaseQueryHelperMaxStorageObjectLimit)
    return std::unexpected(QStringLiteral("The storage diagnostics object breakdown is invalid."));
  QJsonObject object{{QStringLiteral("version"), kDatabaseQueryHelperProtocolVersion},
                    {QStringLiteral("type"), type},
                    {QStringLiteral("operation"), operation},
                    {QStringLiteral("success"), event.success},
                    {QStringLiteral("cancelled"), event.cancelled},
                    {QStringLiteral("finalChunk"), event.finalChunk},
                    {QStringLiteral("sequence"), integer(event.sequence)},
                    {QStringLiteral("totalGroupCount"), integer(event.totalGroupCount)},
                    {QStringLiteral("matchingGroupCount"), integer(event.matchingGroupCount)},
                    {QStringLiteral("totalGroupCountKnown"), event.totalGroupCountKnown},
                    {QStringLiteral("stage"), event.stage},
                    {QStringLiteral("errorMessage"), event.errorMessage}};
  if (!event.cachePath.isEmpty())
  {
    object.insert(QStringLiteral("cachePath"), event.cachePath);
    object.insert(QStringLiteral("cachePathKey"), QString::fromLatin1(event.cachePathKey.toBase64()));
    object.insert(QStringLiteral("cacheRowId"), integer(event.cacheRowId));
    object.insert(QStringLiteral("cacheLastAttemptMs"), integer(event.cacheLastAttemptMs));
    object.insert(QStringLiteral("cacheLastSuccessfulMs"), integer(event.cacheLastSuccessfulMs));
    object.insert(QStringLiteral("cacheFirstIndexedMs"), integer(event.cacheFirstIndexedMs));
    object.insert(QStringLiteral("cacheScope"), event.cacheScope);
  }
  if (!event.groups.isEmpty())
    object.insert(QStringLiteral("groups"), encodeGroups(event.groups));
  if (!event.files.isEmpty())
    object.insert(QStringLiteral("files"), encodeFiles(event.files));
  if (!event.locations.isEmpty())
    object.insert(QStringLiteral("locations"), encodeLocations(event.locations));
  if (!event.groupKey.isEmpty())
    object.insert(QStringLiteral("groupKey"), event.groupKey);
  if (event.overviewMetrics.valid)
    object.insert(QStringLiteral("overviewMetrics"), encodeOverviewMetrics(event.overviewMetrics));
  if (event.groupsSummaryCacheHit)
    object.insert(QStringLiteral("groupsSummaryCacheHit"), true);
  if (!event.groupsLoadPhaseTimings.isEmpty())
    object.insert(QStringLiteral("groupsLoadPhaseTimings"), event.groupsLoadPhaseTimings);
  if (!event.manifestPath.isEmpty())
    object.insert(QStringLiteral("manifestPath"), event.manifestPath);
  if (event.totalFileCount != 0)
    object.insert(QStringLiteral("totalFileCount"), integer(event.totalFileCount));
  if (!event.recommendedKeepPath.isEmpty())
    object.insert(QStringLiteral("recommendedKeepPath"), event.recommendedKeepPath);
  if (event.operation == Operation::VerifyDuplicateGroupPage && event.type == EventType::Result)
  {
    object.insert(QStringLiteral("groupScopeDiscoveryComplete"), event.groupScopeDiscoveryComplete);
    object.insert(QStringLiteral("groupMemberScopes"), encodeStrings(event.groupMemberScopes));
  }
  // VerifyCachePage emits bounded completed-result chunks before its final
  // summary.  Keeping the same payload shape for Data and Result lets the
  // parent retain rows that were finished before a helper timeout.
  if (isCacheVerificationOperation(event.operation)
      && (event.type == EventType::Data || event.type == EventType::Result))
  {
    if (event.cacheCleanup.contentRechecks.size() > 64 || event.cacheCleanup.deferredPathKeys.size() > 64
        || event.cacheCleanup.deferredReason.size() > 32768)
      return std::unexpected(QStringLiteral("The group-verification proof payload is oversized."));
    auto cleanup = event.cacheCleanup;
    cleanup.groupVerification = event.operation == Operation::VerifyDuplicateGroupPage;
    object.insert(QStringLiteral("cacheCleanup"), encodeCacheCleanup(cleanup));
  }
  if (event.operation == Operation::LoadDirectoryIssuePage && event.type == EventType::Result)
    object.insert(QStringLiteral("directoryIssuePage"), encodeDirectoryIssuePage(event.directoryIssuePage));
  if (event.operation == Operation::CountDirectoryIssues && event.type == EventType::Result)
    object.insert(QStringLiteral("directoryIssueCounts"), encodeDirectoryIssueCounts(event.directoryIssueCounts));
  if (event.operation == Operation::LoadDirectoryIssuePreview && event.type == EventType::Result)
  {
    object.insert(QStringLiteral("directoryIssueFound"), event.directoryIssueFound);
    if (event.directoryIssueFound)
    {
      object.insert(QStringLiteral("directoryIssueRecord"),
                   encodeDirectoryIssueRecord(event.directoryIssueRecord));
      object.insert(QStringLiteral("directoryIssueDescendantCount"),
                   integer(event.directoryIssueDescendantCount));
    }
  }
  if (event.operation == Operation::InspectStorage && event.type == EventType::Result)
    object.insert(QStringLiteral("storageDiagnostics"), encodeStorageDiagnostics(event.storageDiagnostics));
  return documentBytes(object, kDatabaseQueryHelperMaxEventBytes);
}

std::expected<DatabaseQueryHelperEvent, QString> decodeDatabaseQueryHelperEvent(
  const QByteArray& json)
{
  auto parsed = parseObject(json, kDatabaseQueryHelperMaxEventBytes);
  if (!parsed)
    return std::unexpected(parsed.error());
  if (auto fields = rejectUnknown(
        *parsed,
        {QStringLiteral("version"), QStringLiteral("type"), QStringLiteral("operation"),
         QStringLiteral("success"), QStringLiteral("cancelled"), QStringLiteral("finalChunk"),
         QStringLiteral("sequence"), QStringLiteral("totalGroupCount"),
         QStringLiteral("matchingGroupCount"),
         QStringLiteral("totalGroupCountKnown"), QStringLiteral("overviewMetrics"), QStringLiteral("stage"),
         QStringLiteral("errorMessage"), QStringLiteral("groups"), QStringLiteral("files"),
         QStringLiteral("locations"), QStringLiteral("groupKey"), QStringLiteral("manifestPath"), QStringLiteral("groupsSummaryCacheHit"),
         QStringLiteral("groupsLoadPhaseTimings"), QStringLiteral("totalFileCount"), QStringLiteral("recommendedKeepPath"),
         QStringLiteral("cacheCleanup"), QStringLiteral("cachePath"),
         QStringLiteral("groupScopeDiscoveryComplete"), QStringLiteral("groupMemberScopes"),
         QStringLiteral("cachePathKey"), QStringLiteral("cacheRowId"),
         QStringLiteral("cacheLastAttemptMs"), QStringLiteral("cacheLastSuccessfulMs"),
         QStringLiteral("cacheFirstIndexedMs"),
         QStringLiteral("cacheScope"), QStringLiteral("directoryIssuePage"),
         QStringLiteral("directoryIssueCounts"), QStringLiteral("directoryIssueFound"),
         QStringLiteral("directoryIssueRecord"), QStringLiteral("directoryIssueDescendantCount"),
         QStringLiteral("storageDiagnostics")});
      !fields)
    return std::unexpected(fields.error());
  const auto version = parsed->constFind(QStringLiteral("version"));
  if (version == parsed->constEnd() || !version->isDouble()
      || version->toInt() != kDatabaseQueryHelperProtocolVersion)
    return std::unexpected(QStringLiteral("Unsupported query helper event version."));
  const auto typeValue = parseString(*parsed, QStringLiteral("type"), false);
  const auto operationValue = parseString(*parsed, QStringLiteral("operation"), false);
  const auto type = typeValue ? parseEventType(*typeValue)
                              : std::expected<EventType, QString>(std::unexpected(typeValue.error()));
  const auto operation = operationValue ? parseOperation(*operationValue)
                                        : std::expected<Operation, QString>(std::unexpected(operationValue.error()));
  const auto sequence = parseInteger(*parsed, QStringLiteral("sequence"), true);
  const auto totalGroups = parseInteger(*parsed, QStringLiteral("totalGroupCount"), true);
  const auto matchingGroups = parseInteger(*parsed, QStringLiteral("matchingGroupCount"), true);
  const auto stage = parseString(*parsed, QStringLiteral("stage"), true);
  const auto error = parseString(*parsed, QStringLiteral("errorMessage"), true);
  const auto success = parsed->constFind(QStringLiteral("success"));
  const auto cancelled = parsed->constFind(QStringLiteral("cancelled"));
  const auto finalChunk = parsed->constFind(QStringLiteral("finalChunk"));
  const auto known = parsed->constFind(QStringLiteral("totalGroupCountKnown"));
  if (!type || !operation || !sequence || !totalGroups || !matchingGroups || !stage || !error
      || success == parsed->constEnd() || !success->isBool()
      || cancelled == parsed->constEnd() || !cancelled->isBool()
      || finalChunk == parsed->constEnd() || !finalChunk->isBool()
      || known == parsed->constEnd() || !known->isBool() || *sequence < 0
      || *totalGroups < 0 || *matchingGroups < 0 || *matchingGroups > *totalGroups)
    return std::unexpected(QStringLiteral("The query helper event contains invalid fields."));
  DatabaseQueryHelperEvent result;
  result.type = *type;
  result.operation = *operation;
  result.sequence = static_cast<int>(*sequence);
  result.totalGroupCount = *totalGroups;
  result.matchingGroupCount = *matchingGroups;
  result.totalGroupCountKnown = known->toBool();
  result.success = success->toBool();
  result.cancelled = cancelled->toBool();
  result.finalChunk = finalChunk->toBool();
  result.stage = *stage;
  result.errorMessage = *error;
  if (parsed->contains(QStringLiteral("groupScopeDiscoveryComplete"))
      || parsed->contains(QStringLiteral("groupMemberScopes")))
  {
    const auto complete = parsed->value(QStringLiteral("groupScopeDiscoveryComplete"));
    const auto members = decodeStrings(*parsed, QStringLiteral("groupMemberScopes"),
                                      kDatabaseQueryHelperMaxScopes);
    if (result.operation != Operation::VerifyDuplicateGroupPage || result.type != EventType::Result
        || !complete.isBool() || !members
        || (!complete.toBool() && !members->isEmpty())
        || (complete.toBool() && (!result.success || result.cancelled)))
      return std::unexpected(QStringLiteral("The group scope discovery result is invalid."));
    result.groupScopeDiscoveryComplete = complete.toBool();
    result.groupMemberScopes = *members;
    for (const QString& scope : result.groupMemberScopes)
      if (scope.isEmpty())
        return std::unexpected(QStringLiteral("A discovered group scope is invalid."));
  }
  result.cachePath = parsed->value(QStringLiteral("cachePath")).toString();
  result.cachePathKey = QByteArray::fromBase64(
    parsed->value(QStringLiteral("cachePathKey")).toString().toLatin1());
  auto cacheRowId = parseInteger(*parsed, QStringLiteral("cacheRowId"), false);
  if (!cacheRowId || *cacheRowId < 0)
    return std::unexpected(QStringLiteral("The query helper cache row identity is invalid."));
  result.cacheRowId = *cacheRowId;
  auto cacheLastAttempt = parseInteger(*parsed, QStringLiteral("cacheLastAttemptMs"), false);
  auto cacheLastSuccessful = parseInteger(
    *parsed, QStringLiteral("cacheLastSuccessfulMs"), false);
  auto cacheFirstIndexed = parseInteger(*parsed, QStringLiteral("cacheFirstIndexedMs"), false);
  if (!cacheLastAttempt || !cacheLastSuccessful || !cacheFirstIndexed
      || *cacheLastAttempt < 0 || *cacheLastSuccessful < 0 || *cacheFirstIndexed < 0)
    return std::unexpected(QStringLiteral("The query helper cache ordering tuple is invalid."));
  result.cacheLastAttemptMs = *cacheLastAttempt;
  result.cacheLastSuccessfulMs = *cacheLastSuccessful;
  result.cacheFirstIndexedMs = *cacheFirstIndexed;
  result.cacheScope = parsed->value(QStringLiteral("cacheScope")).toString();
  result.groupKey = parsed->value(QStringLiteral("groupKey")).toString();
  result.manifestPath = parsed->value(QStringLiteral("manifestPath")).toString();
  if (parsed->contains(QStringLiteral("overviewMetrics")))
  {
    if (result.operation != Operation::LoadGroups || result.type != EventType::Result)
      return std::unexpected(QStringLiteral("Overview metrics are only valid on load-groups results."));
    auto metrics = decodeOverviewMetrics(parsed->value(QStringLiteral("overviewMetrics")));
    if (!metrics)
      return std::unexpected(metrics.error());
    result.overviewMetrics = *metrics;
  }
  if (parsed->contains(QStringLiteral("groupsSummaryCacheHit")))
  {
    if (!parsed->value(QStringLiteral("groupsSummaryCacheHit")).isBool())
      return std::unexpected(QStringLiteral("The group summary cache hit flag is invalid."));
    result.groupsSummaryCacheHit = parsed->value(QStringLiteral("groupsSummaryCacheHit")).toBool();
  }
  if (parsed->contains(QStringLiteral("groupsLoadPhaseTimings")))
  {
    const QJsonValue timings = parsed->value(QStringLiteral("groupsLoadPhaseTimings"));
    if (!timings.isString())
      return std::unexpected(QStringLiteral("The group load phase timings are invalid."));
    result.groupsLoadPhaseTimings = timings.toString().left(512);
  }
  result.recommendedKeepPath = parsed->value(QStringLiteral("recommendedKeepPath")).toString();
  auto totalFile = parseInteger(*parsed, QStringLiteral("totalFileCount"), false);
  if (!totalFile)
    return std::unexpected(totalFile.error());
  result.totalFileCount = *totalFile;
  const auto groups = parsed->constFind(QStringLiteral("groups"));
  if (groups != parsed->constEnd())
  {
    if (!groups->isArray() || groups->toArray().size() > kDatabaseQueryHelperMaxGroups)
      return std::unexpected(QStringLiteral("The query helper group chunk is invalid."));
    for (const QJsonValue& value : groups->toArray())
    {
      auto decoded = decodeGroup(value);
      if (!decoded)
        return std::unexpected(decoded.error());
      result.groups.push_back(*decoded);
    }
  }
  const auto files = parsed->constFind(QStringLiteral("files"));
  if (files != parsed->constEnd())
  {
    if (!files->isArray()
        || files->toArray().size() > maxFilesForOperation(result.operation))
      return std::unexpected(QStringLiteral("The query helper file chunk is invalid."));
    for (const QJsonValue& value : files->toArray())
    {
      auto decoded = decodeFile(value);
      if (!decoded)
        return std::unexpected(decoded.error());
      result.files.push_back(*decoded);
    }
  }
  const auto locations = parsed->constFind(QStringLiteral("locations"));
  if (locations != parsed->constEnd())
  {
    if (!locations->isArray() || locations->toArray().size() > kDatabaseQueryHelperMaxGroups)
      return std::unexpected(QStringLiteral("The query helper location chunk is invalid."));
    for (const QJsonValue& value : locations->toArray())
    {
      auto decoded = decodeLocation(value);
      if (!decoded)
        return std::unexpected(decoded.error());
      result.locations.push_back(*decoded);
    }
  }
  if (isCacheVerificationOperation(result.operation)
      && (result.type == EventType::Data || result.type == EventType::Result))
  {
    auto cleanup = decodeCacheCleanup(parsed->value(QStringLiteral("cacheCleanup")));
    if (!cleanup)
      return std::unexpected(cleanup.error());
    if (cleanup->groupVerification != (result.operation == Operation::VerifyDuplicateGroupPage))
      return std::unexpected(QStringLiteral("The cache-verification purpose does not match its operation."));
    result.cacheCleanup = std::move(*cleanup);
  }
  if (result.operation == Operation::LoadDirectoryIssuePage && result.type == EventType::Result)
  {
    const auto page = decodeDirectoryIssuePage(parsed->value(QStringLiteral("directoryIssuePage")));
    if (!page)
      return std::unexpected(page.error());
    result.directoryIssuePage = *page;
  }
  if (result.operation == Operation::CountDirectoryIssues && result.type == EventType::Result)
  {
    const auto counts = decodeDirectoryIssueCounts(
      parsed->value(QStringLiteral("directoryIssueCounts")));
    if (!counts)
      return std::unexpected(counts.error());
    result.directoryIssueCounts = *counts;
  }
  if (result.operation == Operation::LoadDirectoryIssuePreview && result.type == EventType::Result)
  {
    const auto found = parsed->constFind(QStringLiteral("directoryIssueFound"));
    if (found == parsed->constEnd() || !found->isBool())
      return std::unexpected(QStringLiteral("The directory-issue preview result is invalid."));
    result.directoryIssueFound = found->toBool();
    if (result.directoryIssueFound)
    {
      auto record = decodeDirectoryIssueRecord(
        parsed->value(QStringLiteral("directoryIssueRecord")));
      const auto descendants = parseInteger(
        *parsed, QStringLiteral("directoryIssueDescendantCount"), true);
      if (!record || !descendants || *descendants < 0)
        return std::unexpected(QStringLiteral("The directory-issue preview result is invalid."));
      result.directoryIssueRecord = *record;
      result.directoryIssueDescendantCount = *descendants;
    }
  }
  if (result.operation == Operation::InspectStorage && result.type == EventType::Result)
  {
    auto diagnostics = decodeStorageDiagnostics(
      parsed->value(QStringLiteral("storageDiagnostics")));
    if (!diagnostics)
      return std::unexpected(diagnostics.error());
    result.storageDiagnostics = std::move(*diagnostics);
  }
  return result;
}

}  // namespace dedup
