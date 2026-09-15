#pragma once

#include <QtCore/qglobal.h>
#include <array>

namespace dedup::startup {

[[nodiscard]] constexpr std::array<const char*, 2> requiredQtPluginRelativePaths() noexcept
{
#ifdef QT_DEBUG
  return {
    "platforms/qwindowsd.dll",
    "sqldrivers/qsqlited.dll",
  };
#else
  return {
    "platforms/qwindows.dll",
    "sqldrivers/qsqlite.dll",
  };
#endif
}

}  // namespace dedup::startup
