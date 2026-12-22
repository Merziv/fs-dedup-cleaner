#pragma once

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QStandardPaths>

namespace dedup {

// Isolated test profiles stay in the caller's workspace. Normal sessions always use the standard
// system locations.
inline QString appDataLocation(const QStandardPaths::StandardLocation location)
{
  const QString testRoot = qEnvironmentVariable("FSDC_TEST_APPDATA_ROOT");
  if (!QStandardPaths::isTestModeEnabled() || testRoot.isEmpty()
      || (location != QStandardPaths::AppDataLocation
          && location != QStandardPaths::AppLocalDataLocation))
    return QStandardPaths::writableLocation(location);

  if (!QDir::isAbsolutePath(testRoot))
    return {};

  QString path = QDir(testRoot).filePath(
    location == QStandardPaths::AppDataLocation ? QStringLiteral("roaming")
                                               : QStringLiteral("local"));
  if (!QCoreApplication::organizationName().isEmpty())
    path = QDir(path).filePath(QCoreApplication::organizationName());
  if (!QCoreApplication::applicationName().isEmpty())
    path = QDir(path).filePath(QCoreApplication::applicationName());
  return QDir::cleanPath(path);
}

}  // namespace dedup
