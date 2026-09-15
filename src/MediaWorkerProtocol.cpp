#include "MediaWorkerProtocol.h"

#include <QtCore/QByteArrayView>
#include <limits>

namespace dedup {
namespace {

constexpr QByteArrayView kMagic("FSDM", 4);
constexpr std::uint16_t kVersion = 1;
constexpr qsizetype kHeaderBytes = 12;

void appendU16(QByteArray& bytes, const std::uint16_t value)
{
  const std::uint32_t widened = value;
  bytes.append(static_cast<char>(widened & 0xffU));
  bytes.append(static_cast<char>((widened >> 8U) & 0xffU));
}

void appendU32(QByteArray& bytes, const std::uint32_t value)
{
  for (std::uint32_t shift = 0; shift < 32U; shift += 8U)
  {
    bytes.append(static_cast<char>((value >> shift) & 0xffU));
  }
}

bool readU16(const QByteArray& bytes, qsizetype* offset, std::uint16_t* value)
{
  if (offset == nullptr || value == nullptr || *offset < 0 || bytes.size() - *offset < 2)
  {
    return false;
  }
  const auto first = static_cast<std::uint8_t>(bytes.at(*offset));
  const auto second = static_cast<std::uint8_t>(bytes.at(*offset + 1));
  const std::uint32_t decoded =
    static_cast<std::uint32_t>(first) | (static_cast<std::uint32_t>(second) << 8U);
  *value = static_cast<std::uint16_t>(decoded);
  *offset += 2;
  return true;
}

bool readU32(const QByteArray& bytes, qsizetype* offset, std::uint32_t* value)
{
  if (offset == nullptr || value == nullptr || *offset < 0 || bytes.size() - *offset < 4)
  {
    return false;
  }
  std::uint32_t decoded = 0;
  for (std::uint32_t shift = 0; shift < 32U; shift += 8U)
  {
    decoded |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes.at(*offset))) << shift;
    ++*offset;
  }
  *value = decoded;
  return true;
}

MediaWorkerProtocolResult<QByteArray>
  makeFrame(const MediaWorkerMessageType type, const QByteArray& payload)
{
  if (payload.size() < 0 || payload.size() > static_cast<qsizetype>(MediaWorkerMaxFrameBytes))
  {
    return std::unexpected(MediaWorkerProtocolError::Oversized);
  }
  QByteArray frame;
  frame.reserve(kHeaderBytes + payload.size());
  frame.append(kMagic.data(), kMagic.size());
  appendU16(frame, kVersion);
  appendU16(frame, static_cast<std::uint16_t>(type));
  appendU32(frame, static_cast<std::uint32_t>(payload.size()));
  frame.append(payload);
  return frame;
}

MediaWorkerProtocolResult<QByteArray>
  payloadFor(const QByteArray& frame, const MediaWorkerMessageType expectedType)
{
  if (frame.size() < kHeaderBytes)
  {
    return std::unexpected(MediaWorkerProtocolError::Truncated);
  }
  if (QByteArrayView(frame.constData(), kMagic.size()) != kMagic)
  {
    return std::unexpected(MediaWorkerProtocolError::BadMagic);
  }
  qsizetype offset = kMagic.size();
  std::uint16_t version = 0;
  std::uint16_t type = 0;
  std::uint32_t payloadBytes = 0;
  if (
    !readU16(frame, &offset, &version) || !readU16(frame, &offset, &type)
    || !readU32(frame, &offset, &payloadBytes))
  {
    return std::unexpected(MediaWorkerProtocolError::Truncated);
  }
  if (version != kVersion)
  {
    return std::unexpected(MediaWorkerProtocolError::UnsupportedVersion);
  }
  if (type != static_cast<std::uint16_t>(expectedType))
  {
    return std::unexpected(MediaWorkerProtocolError::UnexpectedMessage);
  }
  if (payloadBytes > MediaWorkerMaxFrameBytes)
  {
    return std::unexpected(MediaWorkerProtocolError::Oversized);
  }
  if (frame.size() - offset < static_cast<qsizetype>(payloadBytes))
  {
    return std::unexpected(MediaWorkerProtocolError::Truncated);
  }
  if (frame.size() - offset != static_cast<qsizetype>(payloadBytes))
  {
    return std::unexpected(MediaWorkerProtocolError::TrailingData);
  }
  return frame.mid(offset, static_cast<qsizetype>(payloadBytes));
}

}  // namespace

MediaWorkerProtocolResult<QByteArray> encodeMediaWorkerRequest(const MediaWorkerRequest& request)
{
  if (
    request.path.isEmpty() || !request.targetSize.isValid() || request.targetSize.width() <= 0
    || request.targetSize.height() <= 0 || request.targetSize.width() > MediaWorkerMaxDimension
    || request.targetSize.height() > MediaWorkerMaxDimension
    || (request.kind != MediaWorkerKind::Image && request.kind != MediaWorkerKind::Video))
  {
    return std::unexpected(MediaWorkerProtocolError::InvalidField);
  }
  const QByteArray pathBytes = request.path.toUtf8();
  if (pathBytes.isEmpty() || pathBytes.size() > static_cast<qsizetype>(MediaWorkerMaxPathBytes))
  {
    return std::unexpected(MediaWorkerProtocolError::Oversized);
  }
  QByteArray payload;
  payload.reserve(9 + pathBytes.size());
  payload.append(static_cast<char>(request.kind));
  appendU16(payload, static_cast<std::uint16_t>(request.targetSize.width()));
  appendU16(payload, static_cast<std::uint16_t>(request.targetSize.height()));
  appendU32(payload, static_cast<std::uint32_t>(pathBytes.size()));
  payload.append(pathBytes);
  return makeFrame(MediaWorkerMessageType::ThumbnailRequest, payload);
}

MediaWorkerProtocolResult<MediaWorkerRequest> decodeMediaWorkerRequest(const QByteArray& frame)
{
  auto payload = payloadFor(frame, MediaWorkerMessageType::ThumbnailRequest);
  if (!payload)
  {
    return std::unexpected(payload.error());
  }
  if (payload->size() < 9)
  {
    return std::unexpected(MediaWorkerProtocolError::Truncated);
  }
  qsizetype offset = 0;
  const auto kind = static_cast<MediaWorkerKind>(static_cast<std::uint8_t>(payload->at(offset++)));
  std::uint16_t width = 0;
  std::uint16_t height = 0;
  std::uint32_t pathBytes = 0;
  if (
    !readU16(*payload, &offset, &width) || !readU16(*payload, &offset, &height)
    || !readU32(*payload, &offset, &pathBytes))
  {
    return std::unexpected(MediaWorkerProtocolError::Truncated);
  }
  if (
    (kind != MediaWorkerKind::Image && kind != MediaWorkerKind::Video) || width == 0 || height == 0
    || width > MediaWorkerMaxDimension || height > MediaWorkerMaxDimension || pathBytes == 0
    || pathBytes > MediaWorkerMaxPathBytes)
  {
    return std::unexpected(MediaWorkerProtocolError::InvalidField);
  }
  if (payload->size() - offset != static_cast<qsizetype>(pathBytes))
  {
    return payload->size() - offset < static_cast<qsizetype>(pathBytes)
             ? std::unexpected(MediaWorkerProtocolError::Truncated)
             : std::unexpected(MediaWorkerProtocolError::TrailingData);
  }
  const QString path = QString::fromUtf8(payload->constData() + offset, pathBytes);
  if (path.isEmpty() || path.contains(QChar::Null))
  {
    return std::unexpected(MediaWorkerProtocolError::InvalidField);
  }
  return MediaWorkerRequest{.kind = kind, .path = path, .targetSize = QSize(width, height)};
}

MediaWorkerProtocolResult<QByteArray> encodeMediaWorkerResponse(const MediaWorkerResponse& response)
{
  if (
    response.status == MediaWorkerStatus::Ok
    && (!response.imageSize.isValid() || response.pngBytes.isEmpty()
        || response.imageSize.width() > MediaWorkerMaxDimension
        || response.imageSize.height() > MediaWorkerMaxDimension))
  {
    return std::unexpected(MediaWorkerProtocolError::InvalidField);
  }
  if (
    response.decodeRoute > MediaWorkerDecodeRoute::WindowsShell
    || response.pngBytes.size() > static_cast<qsizetype>(MediaWorkerMaxFrameBytes - 11U))
  {
    return response.decodeRoute > MediaWorkerDecodeRoute::WindowsShell
             ? std::unexpected(MediaWorkerProtocolError::InvalidField)
             : std::unexpected(MediaWorkerProtocolError::Oversized);
  }
  QByteArray payload;
  payload.reserve(11 + response.pngBytes.size());
  payload.append(static_cast<char>(response.status));
  appendU16(payload, static_cast<std::uint16_t>(qMax(0, response.imageSize.width())));
  appendU16(payload, static_cast<std::uint16_t>(qMax(0, response.imageSize.height())));
  appendU32(payload, static_cast<std::uint32_t>(response.pngBytes.size()));
  payload.append(response.pngBytes);
  payload.append(static_cast<char>(response.decodeRoute));
  payload.append(response.fallbackAttempted ? '\x01' : '\x00');
  return makeFrame(MediaWorkerMessageType::ThumbnailResponse, payload);
}

MediaWorkerProtocolResult<MediaWorkerResponse> decodeMediaWorkerResponse(const QByteArray& frame)
{
  auto payload = payloadFor(frame, MediaWorkerMessageType::ThumbnailResponse);
  if (!payload)
  {
    return std::unexpected(payload.error());
  }
  if (payload->size() < 9)
  {
    return std::unexpected(MediaWorkerProtocolError::Truncated);
  }
  qsizetype offset = 0;
  const auto status =
    static_cast<MediaWorkerStatus>(static_cast<std::uint8_t>(payload->at(offset++)));
  std::uint16_t width = 0;
  std::uint16_t height = 0;
  std::uint32_t pngBytes = 0;
  if (
    !readU16(*payload, &offset, &width) || !readU16(*payload, &offset, &height)
    || !readU32(*payload, &offset, &pngBytes))
  {
    return std::unexpected(MediaWorkerProtocolError::Truncated);
  }
  if (status > MediaWorkerStatus::DecodeFailed || pngBytes > MediaWorkerMaxFrameBytes)
  {
    return std::unexpected(MediaWorkerProtocolError::InvalidField);
  }
  const qsizetype pngOffset = offset;
  const qsizetype bytesAfterHeader = payload->size() - offset;
  if (bytesAfterHeader < static_cast<qsizetype>(pngBytes))
  {
    return std::unexpected(MediaWorkerProtocolError::Truncated);
  }
  const qsizetype trailingBytes = bytesAfterHeader - static_cast<qsizetype>(pngBytes);
  if (trailingBytes != 0 && trailingBytes != 2)
  {
    return trailingBytes < 2 ? std::unexpected(MediaWorkerProtocolError::Truncated)
                             : std::unexpected(MediaWorkerProtocolError::TrailingData);
  }
  if (
    status == MediaWorkerStatus::Ok
    && (width == 0 || height == 0 || width > MediaWorkerMaxDimension || height > MediaWorkerMaxDimension || pngBytes == 0))
  {
    return std::unexpected(MediaWorkerProtocolError::InvalidField);
  }

  MediaWorkerDecodeRoute decodeRoute = MediaWorkerDecodeRoute::Unknown;
  bool fallbackAttempted = false;
  if (trailingBytes == 2)
  {
    offset = pngOffset + static_cast<qsizetype>(pngBytes);
    decodeRoute = static_cast<MediaWorkerDecodeRoute>(
      static_cast<std::uint8_t>(payload->at(offset++)));
    fallbackAttempted = payload->at(offset++) != '\x00';
    if (decodeRoute > MediaWorkerDecodeRoute::WindowsShell)
    {
      return std::unexpected(MediaWorkerProtocolError::InvalidField);
    }
  }
  return MediaWorkerResponse{
    .status = status,
    .imageSize = QSize(width, height),
    .pngBytes = payload->mid(pngOffset, static_cast<qsizetype>(pngBytes)),
    .decodeRoute = decodeRoute,
    .fallbackAttempted = fallbackAttempted};
}

}  // namespace dedup
