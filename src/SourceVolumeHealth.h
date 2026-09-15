#pragma once

#include <QtCore/QHash>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <chrono>

namespace dedup {

enum class SourceVolumeHealthState : unsigned char
{
  Unknown = 0,
  Healthy,
  Warning,
  Unhealthy,
};

struct SourceVolumeHealth
{
  QString rootPath;
  SourceVolumeHealthState state = SourceVolumeHealthState::Unknown;
  QStringList operationalStatus;
  QString warningMessage;
};

struct SourceVolumeHealthProbeResult
{
  QHash<QString, SourceVolumeHealth> volumesByRoot;
  QString errorMessage;
};

class SourceVolumeHealthProbe final
{
public:
  [[nodiscard]] static QString normalizedRoot(const QString& locator);
  [[nodiscard]] static SourceVolumeHealthProbeResult queryCached(
    const QStringList& locators,
    std::chrono::milliseconds timeout = std::chrono::seconds(5),
    std::chrono::milliseconds maximumAge = std::chrono::minutes(1));
};

}  // namespace dedup
