#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QSize>
#include <QtCore/QString>
#include <cstdint>
#include <expected>

namespace dedup {

enum class MediaWorkerMessageType : std::uint8_t
{
  ThumbnailRequest = 1,
  ThumbnailResponse = 2,
};

enum class MediaWorkerKind : std::uint8_t
{
  Image = 1,
  Video = 2,
};

enum class MediaWorkerStatus : std::uint8_t
{
  Ok = 0,
  InvalidRequest = 1,
  Unavailable = 2,
  DecodeFailed = 3,
};

// The route is returned as diagnostics so callers can distinguish a normal
// Qt decode from the Windows thumbnail-handler fallback.  Unknown keeps old
// response frames forward-compatible.
enum class MediaWorkerDecodeRoute : std::uint8_t
{
  Unknown = 0,
  QtMultimedia = 1,
  WindowsShell = 2,
};

enum class MediaWorkerProtocolError : std::uint8_t
{
  Truncated,
  BadMagic,
  UnsupportedVersion,
  UnexpectedMessage,
  Oversized,
  InvalidField,
  TrailingData,
};

struct MediaWorkerRequest final
{
  MediaWorkerKind kind = MediaWorkerKind::Image;
  QString path;
  QSize targetSize;
};

struct MediaWorkerResponse final
{
  MediaWorkerStatus status = MediaWorkerStatus::DecodeFailed;
  QSize imageSize;
  QByteArray pngBytes;
  MediaWorkerDecodeRoute decodeRoute = MediaWorkerDecodeRoute::Unknown;
  bool fallbackAttempted = false;
};

template<typename T>
using MediaWorkerProtocolResult = std::expected<T, MediaWorkerProtocolError>;

inline constexpr std::uint32_t MediaWorkerMaxFrameBytes = 16U * 1024U * 1024U;
inline constexpr std::uint32_t MediaWorkerMaxPathBytes = 64U * 1024U;
inline constexpr int MediaWorkerMaxDimension = 2048;

[[nodiscard]] MediaWorkerProtocolResult<QByteArray>
  encodeMediaWorkerRequest(const MediaWorkerRequest& request);
[[nodiscard]] MediaWorkerProtocolResult<MediaWorkerRequest>
  decodeMediaWorkerRequest(const QByteArray& frame);
[[nodiscard]] MediaWorkerProtocolResult<QByteArray>
  encodeMediaWorkerResponse(const MediaWorkerResponse& response);
[[nodiscard]] MediaWorkerProtocolResult<MediaWorkerResponse>
  decodeMediaWorkerResponse(const QByteArray& frame);

}  // namespace dedup
