#pragma once

#include "SourceVolumeHealth.h"

#include <QtCore/QByteArray>
#include <QtCore/QtTypes>

#include <expected>

namespace dedup {

inline constexpr int kSourceVolumeHealthHelperProtocolVersion = 1;
inline constexpr qsizetype kSourceVolumeHealthHelperMaxRequestBytes = 64 * 1024;
inline constexpr qsizetype kSourceVolumeHealthHelperMaxResultBytes = 256 * 1024;
inline constexpr qint64 kSourceVolumeHealthHelperTimeoutMs = 5'000;
inline constexpr qint64 kSourceVolumeHealthHelperStartTimeoutMs = 2'000;
inline constexpr qint64 kSourceVolumeHealthHelperCancellationGraceMs = 250;
inline constexpr qint64 kSourceVolumeHealthHelperMemoryBytes = 256LL * 1024LL * 1024LL;

struct SourceVolumeHealthHelperRequest final
{
  QStringList locators;
  qint64 timeoutMs = kSourceVolumeHealthHelperTimeoutMs;
};

struct SourceVolumeHealthHelperResponse final
{
  bool success = false;
  bool cancelled = false;
  bool timedOut = false;
  QString errorMessage;
  SourceVolumeHealthProbeResult probe;
};

[[nodiscard]] std::expected<QByteArray, QString>
  encodeSourceVolumeHealthHelperRequest(const SourceVolumeHealthHelperRequest& request);
[[nodiscard]] std::expected<SourceVolumeHealthHelperRequest, QString>
  decodeSourceVolumeHealthHelperRequest(const QByteArray& json);
[[nodiscard]] std::expected<QByteArray, QString>
  encodeSourceVolumeHealthHelperResponse(const SourceVolumeHealthHelperResponse& response);
[[nodiscard]] std::expected<SourceVolumeHealthHelperResponse, QString>
  decodeSourceVolumeHealthHelperResponse(const QByteArray& json);

}  // namespace dedup
