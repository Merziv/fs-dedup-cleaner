#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QByteArrayView>
#include <QtCore/QDateTime>
#include <QtCore/QString>
#include <QtCore/QStringView>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

namespace dedup {

enum class MediaMode : std::uint8_t
{
  Both = 0,
  Photos = 1,
  Videos = 2
};

enum class MediaType : std::uint8_t
{
  Photo = 1,
  Video = 2
};

enum class ScanSchedulingMode : std::uint8_t
{
  Deduplicate = 0,
  Cleanup = 1
};

enum class ScanPhase : std::uint8_t
{
  Idle = 0,
  BaselineDiscovery = 1,
  BaselineHashing = 2,
  JournalReconciliation = 3,
  DeltaApplying = 4,
  FallbackTraversal = 5,
  Finalizing = 6,
  Cancelling = 7
};

enum class ScanKind : std::uint8_t
{
  NewBaseline = 0,
  ResumeBaseline = 1,
  JournalDelta = 2,
  FallbackTraversal = 3
};

// Typed rolling-pipeline state is deliberately separate from the
// human-readable display strings kept in ScanProgress.  The numeric values are stable because they cross the worker/controller
// boundary and are exposed to QML as read-only integer properties.
enum class RollingSlotState : std::uint8_t
{
  Empty = 0,
  Reserving = 1,
  Preparing = 2,
  Validating = 3,
  Sealed = 4,
  CommitQueued = 5,
  Committing = 6,
  Committed = 7,
  Returning = 8,
  Aborted = 9,
};

// A specific reason makes a visible plateau diagnosable without parsing a
// localized status string. `detail` remains optional for a named volume or
// native operation.
enum class ScanWaitReason : std::uint8_t
{
  None = 0,
  DatabaseCommit = 1,
  WriterBackpressure = 2,
  CandidateBackpressure = 3,
  NativeFilesystem = 4,
  SlowVolumeDeferred = 5,
  Finalization = 6,
  CancellationPersistence = 7,
  // A WAL checkpoint is waiting for an application-owned reader to leave.
  // This is deliberately distinct from ordinary database commit backpressure
  // so the UI can explain that result refreshes are being drained for scan
  // progress.
  AppDatabaseReaderDrain = 8,
  // Application-owned readers have been closed, but SQLite still reports a
  // busy WAL checkpoint.  The worker is retrying for the bounded external-pin
  // grace window rather than shrinking a healthy slot or cancelling.
  ExternalDatabaseReaderRetry = 9,
};

enum class ScanCancellationStep : std::uint8_t
{
  None = 0,
  Requested = 1,
  StoppingAdmissions = 2,
  WaitingForNativeCalls = 3,
  SavingHead = 4,
  ReturningPrepared = 5,
  ReloadingCommittedResults = 6,
  Complete = 7,
};

struct DuplicateFile
{
  QString path;
  qint64 sizeBytes = 0;
  int width = -1;
  int height = -1;
  qint64 createdMs = 0;
  qint64 modifiedMs = 0;
  qint64 accessedMs = 0;
  qint64 oldestMs = 0;
  qint64 newestMs = 0;
  MediaType mediaType = MediaType::Photo;
  bool belongsToPartialResult = false;
};

struct DuplicateGroup
{
  QString key;
  QString hashHex;
  qint64 sizeBytes = 0;
  int width = -1;
  int height = -1;
  int occurrences = 0;
  qint64 totalBytes = 0;
  qint64 oldestMs = 0;
  qint64 newestMs = 0;
  MediaType mediaType = MediaType::Photo;
  QString samplePath;
  bool containsPartialResult = false;
};

inline QString mediaTypeLabel(MediaType mediaType)
{
  return mediaType == MediaType::Photo ? QStringLiteral("Photo") : QStringLiteral("Video");
}

inline QString formatTimestamp(qint64 epochMs)
{
  if (epochMs <= 0)
  {
    return QStringLiteral("n/a");
  }

  return QDateTime::fromMSecsSinceEpoch(epochMs).toLocalTime().toString(
    QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

inline QString buildGroupKey(
  const QString& hashHex, qint64 sizeBytes, MediaType mediaType, int width, int height)
{
  // Pre-reserve to avoid intermediate allocations during arg() calls.
  // Typical key format: "abc123|1234567|1|1920|1080" is ~30 chars.
  QString key;
  key.reserve(48);
  key += hashHex;
  key += QLatin1Char('|');
  key += QString::number(sizeBytes);
  key += QLatin1Char('|');
  key += QString::number(static_cast<int>(mediaType));
  key += QLatin1Char('|');
  key += QString::number(width);
  key += QLatin1Char('|');
  key += QString::number(height);
  return key;
}

inline bool isSha256HexDigest(QStringView hashHex)
{
  if (hashHex.size() != 64)
  {
    return false;
  }

  return std::all_of(hashHex.begin(), hashHex.end(), [](QChar character) {
    const ushort code = character.unicode();
    return (code >= '0' && code <= '9') || (code >= 'a' && code <= 'f')
           || (code >= 'A' && code <= 'F');
  });
}

inline bool isSha256Digest(QByteArrayView digest)
{
  return digest.size() == 32;
}

inline std::optional<QByteArray> sha256DigestFromHex(QStringView hashHex)
{
  if (!isSha256HexDigest(hashHex))
  {
    return std::nullopt;
  }

  const QByteArray digest = QByteArray::fromHex(hashHex.toLatin1());
  if (!isSha256Digest(QByteArrayView(digest)))
  {
    return std::nullopt;
  }
  return digest;
}

inline std::optional<QString> sha256HexFromDigest(QByteArrayView digest)
{
  if (!isSha256Digest(digest))
  {
    return std::nullopt;
  }

  return QString::fromLatin1(QByteArray(digest.data(), digest.size()).toHex());
}

// The exact duplicate-group signature encoded by buildGroupKey().
struct GroupSignature
{
  QByteArray hash;
  qint64 sizeBytes = 0;
  int mediaType = 0;
  int width = -1;
  int height = -1;
};

inline std::optional<GroupSignature> parseGroupKey(QStringView key)
{
  const auto parts = key.split(QLatin1Char('|'));
  if (parts.size() != 5)
  {
    return std::nullopt;
  }
  const auto digest = sha256DigestFromHex(parts.at(0));
  bool sizeOk = false;
  bool mediaOk = false;
  bool widthOk = false;
  bool heightOk = false;
  GroupSignature signature;
  signature.sizeBytes = parts.at(1).toLongLong(&sizeOk);
  signature.mediaType = parts.at(2).toInt(&mediaOk);
  signature.width = parts.at(3).toInt(&widthOk);
  signature.height = parts.at(4).toInt(&heightOk);
  if (!digest || !sizeOk || !mediaOk || !widthOk || !heightOk || signature.sizeBytes < 0
      || (signature.mediaType != static_cast<int>(MediaType::Photo)
          && signature.mediaType != static_cast<int>(MediaType::Video)))
  {
    return std::nullopt;
  }
  signature.hash = *digest;
  return signature;
}

inline qint64 minPositive3(qint64 a, qint64 b, qint64 c)
{
  const qint64 minValue = std::min({
    a > 0 ? a : std::numeric_limits<qint64>::max(),
    b > 0 ? b : std::numeric_limits<qint64>::max(),
    c > 0 ? c : std::numeric_limits<qint64>::max(),
  });
  return minValue == std::numeric_limits<qint64>::max() ? 0 : minValue;
}

inline qint64 max3(qint64 a, qint64 b, qint64 c)
{
  // Direct max is faster than loop. Called per file during scan.
  return std::max({a, b, c});
}

}  // namespace dedup
