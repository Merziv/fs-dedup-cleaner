#include "SourceVolumeHealthHelperProtocol.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>

#include <algorithm>
#include <utility>

namespace dedup {
namespace {

QJsonObject healthToJson(const SourceVolumeHealth& health)
{
  QJsonObject object;
  object.insert(QStringLiteral("root"), health.rootPath);
  object.insert(QStringLiteral("state"), static_cast<int>(health.state));
  QJsonArray statuses;
  for (const QString& status : health.operationalStatus)
  {
    statuses.append(status);
  }
  object.insert(QStringLiteral("operational_status"), std::move(statuses));
  object.insert(QStringLiteral("warning"), health.warningMessage);
  return object;
}

std::optional<SourceVolumeHealth> healthFromJson(const QJsonObject& object)
{
  const QString root = object.value(QStringLiteral("root")).toString().trimmed();
  const int stateValue = object.value(QStringLiteral("state")).toInt(-1);
  if (root.isEmpty() || stateValue < static_cast<int>(SourceVolumeHealthState::Unknown)
      || stateValue > static_cast<int>(SourceVolumeHealthState::Unhealthy))
  {
    return std::nullopt;
  }
  SourceVolumeHealth health;
  health.rootPath = root;
  health.state = static_cast<SourceVolumeHealthState>(stateValue);
  const QJsonValue statusValue = object.value(QStringLiteral("operational_status"));
  if (statusValue.isArray())
  {
    for (const QJsonValue& status : statusValue.toArray())
    {
      if (status.isString() && health.operationalStatus.size() < 16)
      {
        health.operationalStatus.push_back(status.toString());
      }
    }
  }
  health.warningMessage = object.value(QStringLiteral("warning")).toString();
  return health;
}

std::expected<QJsonObject, QString> parseObject(
  const QByteArray& bytes, const qsizetype maximumBytes, const QString& kind)
{
  if (bytes.isEmpty() || bytes.size() > maximumBytes)
  {
    return std::unexpected(QStringLiteral("The source-volume health %1 is outside its size limit.")
                             .arg(kind));
  }
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(bytes, &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject())
  {
    return std::unexpected(
      QStringLiteral("The source-volume health %1 is not valid JSON: %2")
        .arg(kind, parseError.errorString()));
  }
  return document.object();
}

}  // namespace

std::expected<QByteArray, QString> encodeSourceVolumeHealthHelperRequest(
  const SourceVolumeHealthHelperRequest& request)
{
  if (request.locators.isEmpty() || request.locators.size() > 128)
  {
    return std::unexpected(QStringLiteral("The source-volume health request has no valid roots."));
  }
  QJsonArray locators;
  for (const QString& locator : request.locators)
  {
    const QString trimmed = locator.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > 32'768)
    {
      return std::unexpected(QStringLiteral("The source-volume health request contains an invalid root."));
    }
    locators.append(trimmed);
  }
  QJsonObject object;
  object.insert(QStringLiteral("protocol"), kSourceVolumeHealthHelperProtocolVersion);
  object.insert(QStringLiteral("locators"), std::move(locators));
  object.insert(
    QStringLiteral("timeout_ms"),
    std::clamp<qint64>(request.timeoutMs, 100, kSourceVolumeHealthHelperTimeoutMs));
  const QByteArray bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
  if (bytes.size() > kSourceVolumeHealthHelperMaxRequestBytes)
  {
    return std::unexpected(QStringLiteral("The source-volume health request is too large."));
  }
  return bytes;
}

std::expected<SourceVolumeHealthHelperRequest, QString> decodeSourceVolumeHealthHelperRequest(
  const QByteArray& json)
{
  auto object = parseObject(json, kSourceVolumeHealthHelperMaxRequestBytes, QStringLiteral("request"));
  if (!object)
  {
    return std::unexpected(object.error());
  }
  if (object->value(QStringLiteral("protocol")).toInt(-1)
      != kSourceVolumeHealthHelperProtocolVersion)
  {
    return std::unexpected(QStringLiteral("The source-volume health protocol version is unsupported."));
  }
  const QJsonValue locatorValue = object->value(QStringLiteral("locators"));
  if (!locatorValue.isArray() || locatorValue.toArray().isEmpty()
      || locatorValue.toArray().size() > 128)
  {
    return std::unexpected(QStringLiteral("The source-volume health request has invalid roots."));
  }
  SourceVolumeHealthHelperRequest request;
  for (const QJsonValue& locator : locatorValue.toArray())
  {
    if (!locator.isString())
    {
      return std::unexpected(QStringLiteral("The source-volume health request has a non-text root."));
    }
    const QString value = locator.toString().trimmed();
    if (value.isEmpty() || value.size() > 32'768)
    {
      return std::unexpected(QStringLiteral("The source-volume health request has an invalid root."));
    }
    request.locators.push_back(value);
  }
  request.timeoutMs = std::clamp<qint64>(
    object->value(QStringLiteral("timeout_ms")).toInteger(kSourceVolumeHealthHelperTimeoutMs),
    100,
    kSourceVolumeHealthHelperTimeoutMs);
  return request;
}

std::expected<QByteArray, QString> encodeSourceVolumeHealthHelperResponse(
  const SourceVolumeHealthHelperResponse& response)
{
  QJsonObject object;
  object.insert(QStringLiteral("protocol"), kSourceVolumeHealthHelperProtocolVersion);
  object.insert(QStringLiteral("success"), response.success);
  object.insert(QStringLiteral("cancelled"), response.cancelled);
  object.insert(QStringLiteral("timed_out"), response.timedOut);
  object.insert(QStringLiteral("error"), response.errorMessage);
  QJsonObject volumes;
  for (auto it = response.probe.volumesByRoot.cbegin();
       it != response.probe.volumesByRoot.cend();
       ++it)
  {
    volumes.insert(it.key(), healthToJson(it.value()));
  }
  object.insert(QStringLiteral("volumes"), std::move(volumes));
  const QByteArray bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
  if (bytes.size() > kSourceVolumeHealthHelperMaxResultBytes)
  {
    return std::unexpected(QStringLiteral("The source-volume health result is too large."));
  }
  return bytes;
}

std::expected<SourceVolumeHealthHelperResponse, QString> decodeSourceVolumeHealthHelperResponse(
  const QByteArray& json)
{
  auto object = parseObject(json, kSourceVolumeHealthHelperMaxResultBytes, QStringLiteral("result"));
  if (!object)
  {
    return std::unexpected(object.error());
  }
  if (object->value(QStringLiteral("protocol")).toInt(-1)
      != kSourceVolumeHealthHelperProtocolVersion)
  {
    return std::unexpected(QStringLiteral("The source-volume health protocol version is unsupported."));
  }
  SourceVolumeHealthHelperResponse response;
  response.success = object->value(QStringLiteral("success")).toBool(false);
  response.cancelled = object->value(QStringLiteral("cancelled")).toBool(false);
  response.timedOut = object->value(QStringLiteral("timed_out")).toBool(false);
  response.errorMessage = object->value(QStringLiteral("error")).toString();
  const QJsonValue volumeValue = object->value(QStringLiteral("volumes"));
  if (!volumeValue.isObject())
  {
    return std::unexpected(QStringLiteral("The source-volume health result has invalid volumes."));
  }
  const QJsonObject volumes = volumeValue.toObject();
  if (volumes.size() > 128)
  {
    return std::unexpected(QStringLiteral("The source-volume health result has too many volumes."));
  }
  for (auto it = volumes.constBegin(); it != volumes.constEnd(); ++it)
  {
    if (!it.value().isObject())
    {
      return std::unexpected(QStringLiteral("The source-volume health result has an invalid volume."));
    }
    const auto health = healthFromJson(it.value().toObject());
    if (!health.has_value() || health->rootPath != it.key())
    {
      return std::unexpected(QStringLiteral("The source-volume health result has an invalid root."));
    }
    response.probe.volumesByRoot.insert(it.key(), *health);
  }
  response.probe.errorMessage = response.errorMessage;
  return response;
}

}  // namespace dedup
