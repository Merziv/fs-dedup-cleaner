#include "MediaWorkerProtocol.h"

#include <QtCore/QByteArray>
#include <QtCore/QSize>
#include <QtCore/QString>
#include <QtCore/QtGlobal>
#include <algorithm>
#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, const std::size_t size)
{
  if (data == nullptr || size > dedup::MediaWorkerMaxFrameBytes + 64U)
  {
    return 0;
  }

  const QByteArray bytes(reinterpret_cast<const char*>(data), static_cast<qsizetype>(size));
  Q_UNUSED(dedup::decodeMediaWorkerRequest(bytes));
  Q_UNUSED(dedup::decodeMediaWorkerResponse(bytes));

  if (size < 5)
  {
    return 0;
  }

  const auto kind =
    (data[0] & 1U) == 0U ? dedup::MediaWorkerKind::Image : dedup::MediaWorkerKind::Video;
  const int width =
    1 + static_cast<int>(data[1] | (data[2] << 8U)) % dedup::MediaWorkerMaxDimension;
  const int height =
    1 + static_cast<int>(data[3] | (data[4] << 8U)) % dedup::MediaWorkerMaxDimension;
  QString path = QString::fromUtf8(bytes.sliced(5));
  path.remove(QChar::Null);
  if (path.isEmpty())
  {
    path = QStringLiteral("C:/fuzz/input.bin");
  }

  const auto encodedRequest = dedup::encodeMediaWorkerRequest({kind, path, QSize(width, height)});
  if (encodedRequest)
  {
    const auto decodedRequest = dedup::decodeMediaWorkerRequest(*encodedRequest);
    if (
      !decodedRequest || decodedRequest->kind != kind || decodedRequest->path != path
      || decodedRequest->targetSize != QSize(width, height))
    {
      qFatal("media worker request round trip failed");
    }
  }

  const auto status = static_cast<dedup::MediaWorkerStatus>(data[0] % 4U);
  const qsizetype payloadSize = std::min<qsizetype>(bytes.size(), 64 * 1024);
  dedup::MediaWorkerResponse response{status, QSize(width, height), bytes.first(payloadSize)};
  if (status == dedup::MediaWorkerStatus::Ok && response.pngBytes.isEmpty())
  {
    response.pngBytes = QByteArray(1, '\0');
  }
  const auto encodedResponse = dedup::encodeMediaWorkerResponse(response);
  if (encodedResponse)
  {
    const auto decodedResponse = dedup::decodeMediaWorkerResponse(*encodedResponse);
    if (
      !decodedResponse || decodedResponse->status != response.status
      || decodedResponse->imageSize != response.imageSize
      || decodedResponse->pngBytes != response.pngBytes)
    {
      qFatal("media worker response round trip failed");
    }
  }
  return 0;
}
