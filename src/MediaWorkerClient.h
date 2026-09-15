#pragma once

#include "MediaWorkerProtocol.h"

#include <QtGui/QImage>
#include <atomic>
#include <memory>
#include <optional>
#include <utility>

namespace dedup {

class MediaWorkerClient final
{
public:
  enum class ErrorCode : std::uint8_t
  {
    None,
    InvalidRequest,
    HelperMissing,
    PipeCreation,
    HandlePolicy,
    AttributePolicy,
    ProcessLaunch,
    JobPolicy,
    ThreadCreation,
    InputWrite,
    OutputRead,
    ProcessWait,
    ProcessExit,
    Protocol,
    DecodedPayload,
  };

  struct Options final
  {
    QString helperPath;
    qint64 imageTimeoutMs = 1500;
    // Video decoding includes the Qt attempt and the Windows thumbnail
    // handler fallback. Keep the complete helper lifetime bounded to four
    // seconds by default.
    qint64 videoTimeoutMs = 4000;
    // When set and true at launch, the helper lowers itself to background CPU
    // and I/O priority so a running scan keeps precedence on shared devices.
    std::shared_ptr<const std::atomic_bool> backgroundPriority;
  };

  struct Result final
  {
    QImage image;
    bool cancelled = false;
    bool timedOut = false;
    bool workerFailed = false;
    ErrorCode errorCode = ErrorCode::None;
    std::optional<MediaWorkerProtocolError> protocolError;
    std::optional<MediaWorkerStatus> workerStatus;
    MediaWorkerDecodeRoute decodeRoute = MediaWorkerDecodeRoute::Unknown;
    bool fallbackAttempted = false;
    qint64 elapsedMs = 0;
    qsizetype responseByteCount = 0;
    quint32 declaredPayloadBytes = 0;
  };

  MediaWorkerClient() = default;
  explicit MediaWorkerClient(Options options) : m_options(std::move(options))
  {}

  [[nodiscard]] Result decodeThumbnail(
    const QString& path,
    const QSize& targetSize,
    MediaWorkerKind kind,
    const std::atomic_bool* cancellationToken = nullptr) const;

private:
  Options m_options;
};

}  // namespace dedup
