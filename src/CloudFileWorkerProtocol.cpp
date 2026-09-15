#include "CloudFileWorkerProtocol.h"

#include <QtCore/QJsonArray>
#include <QtCore/QDir>
#include <algorithm>
#include <cstring>

namespace dedup {
namespace {
QString pathText(const std::filesystem::path& path) { return QString::fromStdWString(path.wstring()); }
bool relativePathSafe(const QString& text, bool allowEmpty = false)
{
  if (text.isEmpty()) return allowEmpty;
  if (text.size() > 32767 || text.contains(QChar::Null) || text.contains(QLatin1Char(':'))
      || text.startsWith(QLatin1Char('/')) || text.startsWith(QLatin1Char('\\'))) return false;
  const auto parts = QString(text).replace(QLatin1Char('\\'), QLatin1Char('/')).split(QLatin1Char('/'));
  return std::all_of(parts.begin(), parts.end(), [](const QString& part) {
    return !part.isEmpty() && part != QLatin1String(".") && part != QLatin1String("..")
           && !part.endsWith(QLatin1Char('.')) && !part.endsWith(QLatin1Char(' '));
  });
}
QJsonObject nativeId(const NativeDirectoryIdentity& id)
{
  return {{"volume", QString::number(id.volumeSerial)},
          {"id", QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(id.fileId.data()), 16).toHex())},
          {"valid", id.available}};
}
bool parseNativeId(const QJsonObject& obj, NativeDirectoryIdentity& id)
{
  bool ok = false; id.volumeSerial = obj.value("volume").toString().toULongLong(&ok);
  const auto encoded = obj.value("id").toString().toLatin1();
  const auto bytes = QByteArray::fromHex(encoded);
  if (!ok || encoded.size() != 32 || bytes.size() != 16 || bytes.toHex() != encoded.toLower()) return false;
  std::memcpy(id.fileId.data(), bytes.constData(), 16);
  id.available = obj.value("valid").toBool(); return true;
}
QJsonObject stamp(const NativeDirectoryTimestamp& value)
{ return {{"s", QString::number(value.secondsSinceUnixEpoch)}, {"ns", static_cast<int>(value.nanoseconds)}}; }
NativeDirectoryTimestamp parseStamp(const QJsonObject& obj)
{ return {obj.value("s").toString().toLongLong(), static_cast<std::uint32_t>(obj.value("ns").toInt())}; }
}

bool cloudMediaExtensionSupported(const QStringView extension)
{
  static const QStringList supported = QStringLiteral(
    "jpg jpeg png bmp gif tif tiff webp heic heif avif mp4 mov mkv avi wmv flv webm m4v ts mpeg mpg")
      .split(QLatin1Char(' '));
  return supported.contains(extension.toString(), Qt::CaseInsensitive);
}

bool validateCloudFileRequest(const CloudFileWorkerRequest& request, QString* error)
{
  const auto fail = [&](const char* message) { if (error) *error = QString::fromLatin1(message); return false; };
  if (request.operation != CloudFileOperation::EnumerateDirectory
      && request.operation != CloudFileOperation::HydrateAndHashMedia
      && request.operation != CloudFileOperation::VerifyIdentity)
    return fail("Invalid cloud operation.");
  if (request.expectedIdentity.deletePending
      || rejectedReparsePoint(request.expectedIdentity.attributes, request.expectedIdentity.reparseTag,
           ReparseAccessPolicy::AllowCloudReadTraversal)
      || (request.expectedParentIdentity
          && (request.expectedParentIdentity->deletePending
              || rejectedReparsePoint(request.expectedParentIdentity->attributes,
                   request.expectedParentIdentity->reparseTag, ReparseAccessPolicy::AllowCloudReadTraversal))))
    return fail("Cloud work requires a supported physical object.");
  if (request.attemptToken.isEmpty() || request.attemptToken.size() > 128
      || !relativePathSafe(request.relativePath, request.operation == CloudFileOperation::EnumerateDirectory))
    return fail("Invalid cloud work identity or relative path.");
  if (request.excludedRelativePaths.size() > 4096 || request.allowedMediaExtensions.size() > 32)
    return fail("Cloud request policy exceeds its bounded size.");
  const QString path = QString(request.relativePath).replace(QLatin1Char('\\'), QLatin1Char('/'));
  for (const QString& excluded : request.excludedRelativePaths)
  {
    if (!relativePathSafe(excluded, true)) return fail("Invalid excluded relative path.");
    const QString normalized = QString(excluded).replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (normalized.isEmpty() || path.compare(normalized, Qt::CaseInsensitive) == 0
        || path.startsWith(normalized + QLatin1Char('/'), Qt::CaseInsensitive))
      return fail("Cloud work is excluded.");
  }
  if (request.operation != CloudFileOperation::EnumerateDirectory)
  {
    if (request.operation == CloudFileOperation::HydrateAndHashMedia && !request.expectedParentIdentity)
      return fail("Cloud content requires expected file and parent identities.");
    const QString extension = path.section(QLatin1Char('.'), -1);
    if (!cloudMediaExtensionSupported(QStringView(extension))
        || request.allowedMediaExtensions.isEmpty()
        || !request.allowedMediaExtensions.contains(extension, Qt::CaseInsensitive))
      return fail("Cloud content is restricted to the selected supported media types.");
    if (!request.expectedDigest.isEmpty() && request.expectedDigest.size() != 32)
      return fail("Invalid expected SHA-256 digest.");
  }
  return true;
}

QJsonObject cloudIdentityToJson(const PhysicalFileIdentity& value)
{
  return {{"volume", QString::number(value.volumeSerial)},
          {"id", QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(value.fileId.data()), 16).toHex())},
          {"change", QString::number(value.changeTime)}, {"size", QString::number(value.sizeBytes)},
          {"links", QString::number(value.linkCount)}, {"deleted", value.deletePending},
          {"path", pathText(value.finalNormalizedPath)}, {"attributes", QString::number(value.attributes)},
          {"tag", QString::number(value.reparseTag)}, {"source", static_cast<int>(value.source)}};
}

std::optional<PhysicalFileIdentity> cloudIdentityFromJson(const QJsonObject& obj)
{
  PhysicalFileIdentity value;
  bool ok = false;
  value.volumeSerial = obj.value("volume").toString().toULongLong(&ok); if (!ok) return {};
  const auto encoded = obj.value("id").toString().toLatin1();
  const auto bytes = QByteArray::fromHex(encoded);
  if (encoded.size() != 32 || bytes.size() != 16 || bytes.toHex() != encoded.toLower()) return {};
  std::memcpy(value.fileId.data(), bytes.constData(), 16);
  value.changeTime = obj.value("change").toString().toLongLong(&ok); if (!ok) return {};
  value.sizeBytes = obj.value("size").toString().toULongLong(&ok); if (!ok) return {};
  value.linkCount = obj.value("links").toString().toULongLong(&ok); if (!ok) return {};
  value.attributes = obj.value("attributes").toString().toUInt(&ok); if (!ok) return {};
  value.reparseTag = obj.value("tag").toString().toUInt(&ok); if (!ok) return {};
  const int source = obj.value("source").toInt(-1);
  if (source < 0 || source > 2) return {};
  value.source = static_cast<PhysicalFileIdentity::Source>(source);
  value.deletePending = obj.value("deleted").toBool();
  const QString path = obj.value("path").toString();
  if (path.size() > 32767 || path.contains(QChar::Null)) return {};
  value.finalNormalizedPath = std::filesystem::path(path.toStdWString());
  return value;
}

QJsonObject cloudEntryToJson(const NativeDirectoryEntry& value)
{
  return {{"path", pathText(value.path)}, {"name", pathText(value.name)},
          {"relative", pathText(value.relativePath)}, {"attributes", QString::number(value.attributes)},
          {"tag", QString::number(value.reparseTag)}, {"size", QString::number(value.size)},
          {"created", stamp(value.creationTimeUtc)}, {"accessed", stamp(value.lastAccessTimeUtc)},
          {"modified", stamp(value.lastWriteTimeUtc)}, {"parent", nativeId(value.parentIdentity)},
          {"identity", nativeId(value.identity)}};
}

std::optional<NativeDirectoryEntry> cloudEntryFromJson(const QJsonObject& obj)
{
  NativeDirectoryEntry value;
  const QString relative = obj.value("relative").toString();
  const QString name = obj.value("name").toString();
  if (!relativePathSafe(relative) || !relativePathSafe(name)
      || name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\'))) return {};
  value.path = std::filesystem::path(obj.value("path").toString().toStdWString());
  value.name = std::filesystem::path(name.toStdWString());
  value.relativePath = std::filesystem::path(relative.toStdWString());
  bool ok = false;
  value.attributes = obj.value("attributes").toString().toUInt(&ok); if (!ok) return {};
  value.reparseTag = obj.value("tag").toString().toUInt(&ok); if (!ok) return {};
  value.size = obj.value("size").toString().toULongLong(&ok); if (!ok) return {};
  if (!parseNativeId(obj.value("parent").toObject(), value.parentIdentity)
      || !parseNativeId(obj.value("identity").toObject(), value.identity)) return {};
  value.creationTimeUtc = parseStamp(obj.value("created").toObject());
  value.lastAccessTimeUtc = parseStamp(obj.value("accessed").toObject());
  value.lastWriteTimeUtc = parseStamp(obj.value("modified").toObject());
  return value;
}

QJsonObject cloudRequestToJson(const CloudFileWorkerRequest& request)
{
  QJsonObject obj{{"operation", static_cast<int>(request.operation)}, {"relative", request.relativePath},
                  {"expected", cloudIdentityToJson(request.expectedIdentity)},
                  {"excluded", QJsonArray::fromStringList(request.excludedRelativePaths)},
                  {"extensions", QJsonArray::fromStringList(request.allowedMediaExtensions)},
                  {"digest", QString::fromLatin1(request.expectedDigest.toHex())},
                  {"attempt", request.attemptToken}};
  if (request.expectedParentIdentity) obj.insert("parent", cloudIdentityToJson(*request.expectedParentIdentity));
  return obj;
}

std::optional<CloudFileWorkerRequest> cloudRequestFromJson(const QJsonObject& obj)
{
  CloudFileWorkerRequest request;
  const int operation = obj.value("operation").toInt(-1);
  if (operation < 0 || operation > static_cast<int>(CloudFileOperation::VerifyIdentity)) return {};
  request.operation = static_cast<CloudFileOperation>(operation);
  request.relativePath = obj.value("relative").toString();
  request.attemptToken = obj.value("attempt").toString();
  auto expected = cloudIdentityFromJson(obj.value("expected").toObject());
  if (!expected) return {};
  request.expectedIdentity = *expected;
  if (obj.contains("parent"))
  { request.expectedParentIdentity = cloudIdentityFromJson(obj.value("parent").toObject()); if (!request.expectedParentIdentity) return {}; }
  for (const auto& value : obj.value("excluded").toArray()) request.excludedRelativePaths.push_back(value.toString());
  for (const auto& value : obj.value("extensions").toArray()) request.allowedMediaExtensions.push_back(value.toString());
  const QByteArray digest = obj.value("digest").toString().toLatin1();
  request.expectedDigest = QByteArray::fromHex(digest);
  if (request.expectedDigest.toHex() != digest.toLower() || !validateCloudFileRequest(request)) return {};
  return request;
}

QJsonObject cloudResultToJson(const CloudFileWorkerResult& value)
{
  QJsonObject object{{"status", static_cast<int>(value.status)}, {"identity", cloudIdentityToJson(value.identity)},
          {"digest", QString::fromLatin1(value.sha256.toHex())}, {"width", value.width},
          {"height", value.height}, {"error", value.error.left(1024)}};
  if (value.hasTimestamps)
    object.insert("timestamps", QJsonObject{{"created", QString::number(value.createdMs)},
      {"modified", QString::number(value.modifiedMs)}, {"accessed", QString::number(value.accessedMs)}});
  return object;
}

std::optional<CloudFileWorkerResult> cloudResultFromJson(const QJsonObject& obj)
{
  CloudFileWorkerResult value;
  const int status = obj.value("status").toInt(-1);
  if (status < 0 || status > static_cast<int>(CloudFileStatus::ConfirmedIdentityChange)) return {};
  value.status = static_cast<CloudFileStatus>(status);
  auto identity = cloudIdentityFromJson(obj.value("identity").toObject());
  if (!identity) return {};
  value.identity = *identity;
  const auto encoded = obj.value("digest").toString().toLatin1();
  value.sha256 = QByteArray::fromHex(encoded);
  if ((!encoded.isEmpty() && (encoded.size() != 64 || value.sha256.size() != 32))
      || value.sha256.toHex() != encoded.toLower()) return {};
  value.width = obj.value("width").toInt(); value.height = obj.value("height").toInt();
  value.error = obj.value("error").toString().left(1024);
  if (obj.contains("timestamps"))
  {
    const auto timestamps = obj.value("timestamps").toObject();
    bool ok = false;
    value.createdMs = timestamps.value("created").toString().toLongLong(&ok); if (!ok) return {};
    value.modifiedMs = timestamps.value("modified").toString().toLongLong(&ok); if (!ok) return {};
    value.accessedMs = timestamps.value("accessed").toString().toLongLong(&ok); if (!ok) return {};
    value.hasTimestamps = true;
  }
  return value;
}
} // namespace dedup
