#include "MediaWorkerProtocol.h"

#include <QtCore/QBuffer>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QEventLoop>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtGui/QImageReader>
#include <QtMultimedia/QMediaPlayer>
#include <QtMultimedia/QVideoFrame>
#include <QtMultimedia/QVideoSink>
#include <array>
#include <cstdio>
#include <utility>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <shobjidl_core.h>
#include <windows.h>
#endif

namespace {

QImage decodeImage(const dedup::MediaWorkerRequest& request)
{
  QImageReader reader(request.path);
  reader.setAutoTransform(true);
  const QSize sourceSize = reader.size();
  if (sourceSize.isValid())
  {
    QSize scaled = sourceSize;
    scaled.scale(request.targetSize, Qt::KeepAspectRatio);
    reader.setScaledSize(scaled);
  }
  else
  {
    reader.setScaledSize(request.targetSize);
  }
  return reader.read();
}

struct VideoDecodeResult final
{
  QImage image;
  dedup::MediaWorkerDecodeRoute route = dedup::MediaWorkerDecodeRoute::Unknown;
  bool fallbackAttempted = false;
};

#ifdef Q_OS_WIN

QImage decodeWindowsShellThumbnail(const QString& path, const QSize& targetSize)
{
  const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const bool shouldUninitialize = SUCCEEDED(comResult);
  if (FAILED(comResult) && comResult != RPC_E_CHANGED_MODE)
  {
    return {};
  }

  IShellItem* shellItem = nullptr;
  const std::wstring nativePath = QDir::toNativeSeparators(path).toStdWString();
  HRESULT result = SHCreateItemFromParsingName(
    nativePath.c_str(), nullptr, IID_PPV_ARGS(&shellItem));
  if (FAILED(result) || shellItem == nullptr)
  {
    if (shouldUninitialize)
    {
      CoUninitialize();
    }
    return {};
  }

  IShellItemImageFactory* imageFactory = nullptr;
  result = shellItem->QueryInterface(IID_PPV_ARGS(&imageFactory));
  shellItem->Release();
  if (FAILED(result) || imageFactory == nullptr)
  {
    if (shouldUninitialize)
    {
      CoUninitialize();
    }
    return {};
  }

  const SIZE requestedSize{qMax(1, targetSize.width()), qMax(1, targetSize.height())};
  HBITMAP bitmap = nullptr;
  result = imageFactory->GetImage(
    requestedSize,
    SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT | SIIGBF_THUMBNAILONLY,
    &bitmap);
  imageFactory->Release();
  if (FAILED(result) || bitmap == nullptr)
  {
    if (shouldUninitialize)
    {
      CoUninitialize();
    }
    return {};
  }

  BITMAP bitmapInfo{};
  QImage image;
  if (GetObjectW(bitmap, sizeof(bitmapInfo), &bitmapInfo) != 0
      && bitmapInfo.bmWidth > 0 && bitmapInfo.bmHeight > 0)
  {
    image = QImage(bitmapInfo.bmWidth, bitmapInfo.bmHeight, QImage::Format_ARGB32);
    BITMAPINFO dibInfo{};
    dibInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    dibInfo.bmiHeader.biWidth = bitmapInfo.bmWidth;
    dibInfo.bmiHeader.biHeight = -bitmapInfo.bmHeight;
    dibInfo.bmiHeader.biPlanes = 1;
    dibInfo.bmiHeader.biBitCount = 32;
    dibInfo.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(nullptr);
    const int rows = screen == nullptr
                       ? 0
                       : GetDIBits(
                           screen,
                           bitmap,
                           0,
                           static_cast<UINT>(bitmapInfo.bmHeight),
                           image.bits(),
                           &dibInfo,
                           DIB_RGB_COLORS);
    if (screen != nullptr)
    {
      ReleaseDC(nullptr, screen);
    }
    if (rows != bitmapInfo.bmHeight)
    {
      image = {};
    }
    else
    {
      // A few thumbnail handlers return opaque pixels with a zero alpha
      // channel. Treat an entirely zero channel as opaque; preserve real
      // alpha when the handler supplies it.
      bool hasAlpha = false;
      for (int y = 0; y < image.height() && !hasAlpha; ++y)
      {
        const auto* row = reinterpret_cast<const QRgb*>(image.constScanLine(y));
        for (int x = 0; x < image.width(); ++x)
        {
          if (qAlpha(row[x]) != 0)
          {
            hasAlpha = true;
            break;
          }
        }
      }
      if (!hasAlpha)
      {
        for (int y = 0; y < image.height(); ++y)
        {
          auto* row = reinterpret_cast<QRgb*>(image.scanLine(y));
          for (int x = 0; x < image.width(); ++x)
          {
            row[x] |= 0xff000000U;
          }
        }
      }
    }
  }
  DeleteObject(bitmap);
  if (shouldUninitialize)
  {
    CoUninitialize();
  }
  return image;
}

#endif

VideoDecodeResult decodeVideo(const dedup::MediaWorkerRequest& request)
{
  QMediaPlayer player;
  QVideoSink sink;
  QEventLoop loop;
  QTimer timeout;
  timeout.setSingleShot(true);
  constexpr int kQtDecodeBudgetMs = 1800;
  timeout.setInterval(kQtDecodeBudgetMs);
  QImage image;
  QObject::connect(&sink, &QVideoSink::videoFrameChanged, &loop, [&](const QVideoFrame& frame) {
    if (!frame.isValid())
    {
      return;
    }
    image = frame.toImage();
    if (!image.isNull())
    {
      loop.quit();
    }
  });
  QObject::connect(
    &player, &QMediaPlayer::errorOccurred, &loop, [&](QMediaPlayer::Error, const QString&) {
      loop.quit();
    });
  QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
  player.setVideoSink(&sink);
  player.setSource(QUrl::fromLocalFile(request.path));
  timeout.start();
  player.play();
  loop.exec();
  player.stop();
  if (!image.isNull())
  {
    return VideoDecodeResult{
      .image = std::move(image),
      .route = dedup::MediaWorkerDecodeRoute::QtMultimedia,
      .fallbackAttempted = false};
  }

  VideoDecodeResult result;
  result.fallbackAttempted = true;
#ifdef Q_OS_WIN
  result.image = decodeWindowsShellThumbnail(request.path, request.targetSize);
  if (!result.image.isNull())
  {
    result.route = dedup::MediaWorkerDecodeRoute::WindowsShell;
  }
#else
  static_cast<void>(request);
#endif
  return result;
}

int writeResponse(const dedup::MediaWorkerResponse& response)
{
  auto frame = dedup::encodeMediaWorkerResponse(response);
  if (!frame)
  {
    return 4;
  }
  QFile output;
  if (!output.open(stdout, QIODevice::WriteOnly))
  {
    return 5;
  }
  return output.write(*frame) == frame->size() && output.flush() ? 0 : 6;
}

bool readExact(FILE* input, char* destination, std::size_t bytes)
{
  if (input == nullptr || destination == nullptr)
  {
    return false;
  }
  std::size_t offset = 0;
  while (offset < bytes)
  {
    const std::size_t read = std::fread(destination + offset, 1, bytes - offset, input);
    if (read == 0)
    {
      return false;
    }
    offset += read;
  }
  return true;
}

bool readRequestFrame(QByteArray* frame)
{
  if (frame == nullptr)
  {
    return false;
  }
  constexpr std::size_t headerBytes = 12;
  constexpr std::uint32_t maxRequestPayloadBytes = 9U + dedup::MediaWorkerMaxPathBytes;
  std::array<char, headerBytes> header{};
  if (!readExact(stdin, header.data(), header.size()))
  {
    return false;
  }
  const auto byte = [&header](const std::size_t index) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(header.at(index)));
  };
  const std::uint32_t payloadBytes =
    byte(8) | (byte(9) << 8U) | (byte(10) << 16U) | (byte(11) << 24U);
  if (payloadBytes > maxRequestPayloadBytes)
  {
    return false;
  }
  frame->resize(static_cast<qsizetype>(headerBytes + payloadBytes));
  std::copy(header.cbegin(), header.cend(), frame->begin());
  if (
    payloadBytes > 0
    && !readExact(stdin, frame->data() + headerBytes, static_cast<std::size_t>(payloadBytes)))
  {
    return false;
  }
  const int trailing = std::fgetc(stdin);
  return trailing == EOF && std::ferror(stdin) == 0;
}

}  // namespace

int main(int argc, char* argv[])
{
  QCoreApplication application(argc, argv);
  if (!application.arguments().contains(QStringLiteral("--stdio")))
  {
    return 2;
  }
#ifdef Q_OS_WIN
  if (application.arguments().contains(QStringLiteral("--background")))
  {
    // A scan is running: yield CPU, I/O and memory priority to its reads.
    // Background mode can only be entered by the process itself. A failure
    // leaves normal priority, which must never fail the preview.
    static_cast<void>(SetPriorityClass(GetCurrentProcess(), PROCESS_MODE_BACKGROUND_BEGIN));
  }
  if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1)
  {
    return 7;
  }
#endif
  QImageReader::setAllocationLimit(96);
  QByteArray requestFrame;
  if (!readRequestFrame(&requestFrame))
  {
    return writeResponse(
      dedup::MediaWorkerResponse{dedup::MediaWorkerStatus::InvalidRequest, {}, {}});
  }
  auto request = dedup::decodeMediaWorkerRequest(requestFrame);
  if (!request)
  {
    return writeResponse(
      dedup::MediaWorkerResponse{dedup::MediaWorkerStatus::InvalidRequest, {}, {}});
  }
  const QFileInfo source(request->path);
  if (!source.exists() || !source.isFile())
  {
    return writeResponse(dedup::MediaWorkerResponse{dedup::MediaWorkerStatus::Unavailable, {}, {}});
  }

  VideoDecodeResult videoResult;
  QImage image;
  if (request->kind == dedup::MediaWorkerKind::Video)
  {
    videoResult = decodeVideo(*request);
    image = std::move(videoResult.image);
  }
  else
  {
    image = decodeImage(*request);
  }
  if (image.isNull())
  {
    return writeResponse(
      dedup::MediaWorkerResponse{
        dedup::MediaWorkerStatus::DecodeFailed,
        {},
        {},
        videoResult.route,
        videoResult.fallbackAttempted});
  }
  image = image.scaled(request->targetSize, Qt::KeepAspectRatio, Qt::SmoothTransformation);
  QByteArray png;
  QBuffer buffer(&png);
  if (
    !buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")
    || png.size() > static_cast<qsizetype>(dedup::MediaWorkerMaxFrameBytes - 32U))
  {
    return writeResponse(
      dedup::MediaWorkerResponse{
        dedup::MediaWorkerStatus::DecodeFailed,
        {},
        {},
        videoResult.route,
        videoResult.fallbackAttempted});
  }
  return writeResponse(dedup::MediaWorkerResponse{
    dedup::MediaWorkerStatus::Ok,
    image.size(),
    png,
    videoResult.route,
    videoResult.fallbackAttempted});
}
