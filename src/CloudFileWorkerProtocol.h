#pragma once

#include "FileIdentity.h"
#include "NativeDirectoryWalker.h"
#include <QtCore/QByteArray>
#include <QtCore/QStringList>
#include <QtCore/QVector>
#include <QtCore/QJsonObject>
#include <optional>

namespace dedup {

enum class CloudFileOperation : std::uint8_t
{
  EnumerateDirectory,
  HydrateAndHashMedia,
  VerifyIdentity,
};

enum class CloudFileStatus : std::uint8_t
{
  Completed,
  DeferredNoProgress,
  DeferredProvider,
  Cancelled,
  InvalidRequest,
  AuthorizationFailed,
  WorkerUnavailable,
  // These two are sent only after a no-follow lookup under the root and a fresh root proof.
  // Provider errors and an unbound scope never prove either one.
  ConfirmedMissing,
  ConfirmedIdentityChange,
};

struct CloudFileWorkerRequest final
{
  CloudFileOperation operation{CloudFileOperation::HydrateAndHashMedia};
  QString relativePath;
  PhysicalFileIdentity expectedIdentity;
  std::optional<PhysicalFileIdentity> expectedParentIdentity;
  QStringList excludedRelativePaths;
  // Further restricts the worker's built-in supported media allowlist.
  QStringList allowedMediaExtensions;
  QByteArray expectedDigest;
  QString attemptToken;
};

struct CloudFileProgress final
{
  quint64 onDiskBytes = 0;
  quint64 validatedBytes = 0;
  quint64 hashedBytes = 0;
  quint64 directoryEntries = 0;
};

struct CloudFileWorkerResult final
{
  CloudFileStatus status{CloudFileStatus::WorkerUnavailable};
  PhysicalFileIdentity identity;
  QByteArray sha256;
  int width = 0;
  int height = 0;
  QString error;
  bool helperQuarantined = false;
  // Native timestamps from the same post-hydration snapshot. Older or injected helpers may omit
  // them, and callers then keep the existing metadata.
  bool hasTimestamps = false;
  qint64 createdMs = 0;
  qint64 modifiedMs = 0;
  qint64 accessedMs = 0;
  [[nodiscard]] bool completed() const noexcept { return status == CloudFileStatus::Completed; }
  [[nodiscard]] bool invalidatesExpectedIdentity() const noexcept
  {
    return status == CloudFileStatus::ConfirmedMissing
      || status == CloudFileStatus::ConfirmedIdentityChange;
  }
};

inline constexpr qsizetype CloudFileMaxFrameBytes = 1024 * 1024;
inline constexpr qsizetype CloudFileMaxRequestBytes = 256 * 1024;
inline constexpr qsizetype CloudFileDirectoryBatchSize = 128;

[[nodiscard]] bool validateCloudFileRequest(const CloudFileWorkerRequest&, QString* error = nullptr);
[[nodiscard]] bool cloudMediaExtensionSupported(QStringView extension);
[[nodiscard]] QJsonObject cloudIdentityToJson(const PhysicalFileIdentity&);
[[nodiscard]] std::optional<PhysicalFileIdentity> cloudIdentityFromJson(const QJsonObject&);
[[nodiscard]] QJsonObject cloudEntryToJson(const NativeDirectoryEntry&);
[[nodiscard]] std::optional<NativeDirectoryEntry> cloudEntryFromJson(const QJsonObject&);
[[nodiscard]] QJsonObject cloudRequestToJson(const CloudFileWorkerRequest&);
[[nodiscard]] std::optional<CloudFileWorkerRequest> cloudRequestFromJson(const QJsonObject&);
[[nodiscard]] QJsonObject cloudResultToJson(const CloudFileWorkerResult&);
[[nodiscard]] std::optional<CloudFileWorkerResult> cloudResultFromJson(const QJsonObject&);

} // namespace dedup
