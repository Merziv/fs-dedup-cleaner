#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"

#include <QtCore/QByteArray>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <algorithm>
#include <array>
#include <cwctype>
#include <limits>
#include <mutex>
#include <optional>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>
#endif

namespace dedup {

namespace {

constexpr std::array<std::wstring_view, 10> kStaticProtectedNames{
  L"$Recycle.Bin",
  L"System Volume Information",
  L"Recycler",
  L"Recycled",
  L"Recovery",
  L"Config.Msi",
  L"Windows",
  L"Program Files",
  L"Program Files (x86)",
  L"ProgramData",
};

[[nodiscard]] bool separator(wchar_t character) noexcept
{
  return character == L'\\' || character == L'/';
}

[[nodiscard]] bool equalInsensitive(std::wstring_view left, std::wstring_view right) noexcept
{
#ifdef _WIN32
  if (left.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())
      || right.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
  {
    return false;
  }
  return CompareStringOrdinal(
           left.data(), static_cast<int>(left.size()), right.data(),
           static_cast<int>(right.size()), TRUE)
         == CSTR_EQUAL;
#else
  if (left.size() != right.size())
  {
    return false;
  }
  for (std::size_t index = 0U; index < left.size(); ++index)
  {
    if (std::towlower(left[index]) != std::towlower(right[index]))
    {
      return false;
    }
  }
  return true;
#endif
}

[[nodiscard]] bool startsWithInsensitive(
  const std::wstring_view value, const std::wstring_view prefix) noexcept
{
  return value.size() >= prefix.size()
         && equalInsensitive(value.substr(0U, prefix.size()), prefix);
}

[[nodiscard]] QString cleanComparableApplicationPath(QString path)
{
  path = QDir::fromNativeSeparators(QDir::cleanPath(std::move(path)));
  if (path.startsWith(QStringLiteral("//?/UNC/"), Qt::CaseInsensitive)
      || path.startsWith(QStringLiteral("//./UNC/"), Qt::CaseInsensitive))
  {
    path = QStringLiteral("//") + path.mid(8);
  }
  else if (path.startsWith(QStringLiteral("//?/"), Qt::CaseInsensitive)
           || path.startsWith(QStringLiteral("//./"), Qt::CaseInsensitive))
  {
    path = path.mid(4);
  }
  while (path.size() > 3 && path.endsWith(QLatin1Char('/')))
  {
    path.chop(1);
  }
  return path;
}

[[nodiscard]] QString normalizedComparablePath(const std::wstring_view path)
{
  return cleanComparableApplicationPath(
    QString::fromWCharArray(path.data(), static_cast<qsizetype>(path.size())));
}

#ifdef _WIN32
[[nodiscard]] QString finalApplicationDirectoryPath(const QString& path)
{
  const std::wstring native = QDir::toNativeSeparators(path).toStdWString();
  const HANDLE handle = CreateFileW(
    native.c_str(),
    FILE_READ_ATTRIBUTES,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_BACKUP_SEMANTICS,
    nullptr);
  if (handle == INVALID_HANDLE_VALUE)
  {
    return {};
  }
  const DWORD required = GetFinalPathNameByHandleW(
    handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (required == 0)
  {
    CloseHandle(handle);
    return {};
  }
  std::wstring buffer(static_cast<std::size_t>(required) + 1U, L'\0');
  const DWORD written = GetFinalPathNameByHandleW(
    handle,
    buffer.data(),
    static_cast<DWORD>(buffer.size()),
    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  CloseHandle(handle);
  if (written == 0 || static_cast<std::size_t>(written) >= buffer.size())
  {
    return {};
  }
  return normalizedComparablePath(std::wstring_view(buffer.data(), written));
}

[[nodiscard]] QString shortApplicationDirectoryPath(const QString& path)
{
  const std::wstring native = QDir::toNativeSeparators(path).toStdWString();
  if (native.empty())
  {
    return {};
  }
  const DWORD required = GetShortPathNameW(native.c_str(), nullptr, 0U);
  if (required == 0U)
  {
    return {};
  }
  std::wstring buffer(static_cast<std::size_t>(required) + 1U, L'\0');
  const DWORD written = GetShortPathNameW(
    native.c_str(), buffer.data(), static_cast<DWORD>(buffer.size()));
  if (written == 0U || static_cast<std::size_t>(written) >= buffer.size())
  {
    return {};
  }
  return normalizedComparablePath(std::wstring_view(buffer.data(), written));
}

// Only for classification. It follows reparse points to compare the final directory with the
// application directory, so never treat the result as authorization. Callers still use the
// no-follow authorization and traversal APIs.
[[nodiscard]] QString finalPathForApplicationAlias(const std::wstring_view path)
{
  const QString nativePath = QDir::toNativeSeparators(
    QString::fromWCharArray(path.data(), static_cast<qsizetype>(path.size())));
  const DWORD attributes = GetFileAttributesW(
    reinterpret_cast<LPCWSTR>(nativePath.utf16()));
  if (attributes == INVALID_FILE_ATTRIBUTES)
  {
    return {};
  }
  const DWORD flags = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0U
                        ? FILE_FLAG_BACKUP_SEMANTICS
                        : FILE_ATTRIBUTE_NORMAL;
  const HANDLE handle = CreateFileW(
    reinterpret_cast<LPCWSTR>(nativePath.utf16()),
    FILE_READ_ATTRIBUTES,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    flags,
    nullptr);
  if (handle == INVALID_HANDLE_VALUE)
  {
    return {};
  }
  const DWORD required = GetFinalPathNameByHandleW(
    handle, nullptr, 0U, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (required == 0U)
  {
    CloseHandle(handle);
    return {};
  }
  std::wstring buffer(static_cast<std::size_t>(required) + 1U, L'\0');
  const DWORD written = GetFinalPathNameByHandleW(
    handle,
    buffer.data(),
    static_cast<DWORD>(buffer.size()),
    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  CloseHandle(handle);
  if (written == 0U || static_cast<std::size_t>(written) >= buffer.size())
  {
    return {};
  }
  return normalizedComparablePath(std::wstring_view(buffer.data(), written));
}

[[nodiscard]] bool pathMayBeApplicationAlias(const std::wstring_view path)
{
  // Reparse aliases need a final-path lookup. Short-name aliases normally contain '~', and complete
  // short spellings are already in the prefix list, so ordinary scan entries don't need a
  // filesystem open.
  const QString nativePath = QDir::toNativeSeparators(
    QString::fromWCharArray(path.data(), static_cast<qsizetype>(path.size())));
  const DWORD attributes = GetFileAttributesW(
    reinterpret_cast<LPCWSTR>(nativePath.utf16()));
  if (attributes != INVALID_FILE_ATTRIBUTES
      && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U)
  {
    return true;
  }
  return path.find(L'~') != std::wstring_view::npos;
}
#endif

[[nodiscard]] bool isApplicationDirectoryOrDescendant(
  const std::wstring_view path,
  const bool resolveApplicationAliases)
{
  const QString candidate = normalizedComparablePath(path);
  const auto matchesApplicationPrefix = [](const QString& value) {
    return std::ranges::any_of(
      intrinsicApplicationDirectoryPrefixes(), [&](const QString& applicationDirectory) {
        return value.compare(applicationDirectory, Qt::CaseInsensitive) == 0
               || value.startsWith(
                 applicationDirectory + QLatin1Char('/'), Qt::CaseInsensitive);
      });
  };
  if (matchesApplicationPrefix(candidate))
  {
    return true;
  }
#ifdef _WIN32
  if (resolveApplicationAliases || pathMayBeApplicationAlias(path))
  {
    const QString finalPath = finalPathForApplicationAlias(path);
    if (!finalPath.isEmpty() && matchesApplicationPrefix(finalPath))
    {
      return true;
    }
  }
#endif
  return false;
}

#ifdef _WIN32
[[nodiscard]] QByteArray applicationDirectoryPhysicalIdentity()
{
  const QStringList& directories = intrinsicApplicationDirectoryPrefixes();
  const std::wstring path = directories.isEmpty()
                              ? std::wstring()
                              : QDir::toNativeSeparators(directories.constFirst()).toStdWString();
  if (path.empty())
  {
    return QByteArrayLiteral("no-application-directory");
  }
  const HANDLE handle = CreateFileW(
    path.c_str(),
    FILE_READ_ATTRIBUTES,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
    nullptr);
  if (handle == INVALID_HANDLE_VALUE)
  {
    return QByteArrayLiteral("identity-unavailable");
  }
  FILE_ID_INFO identity{};
  const BOOL queried = GetFileInformationByHandleEx(
    handle, FileIdInfo, &identity, static_cast<DWORD>(sizeof(identity)));
  CloseHandle(handle);
  if (!queried)
  {
    return QByteArrayLiteral("identity-unavailable");
  }
  QByteArray result;
  result.reserve(static_cast<qsizetype>(sizeof(identity.VolumeSerialNumber)
                                        + sizeof(identity.FileId.Identifier)));
  result.append(
    reinterpret_cast<const char*>(&identity.VolumeSerialNumber),
    static_cast<qsizetype>(sizeof(identity.VolumeSerialNumber)));
  result.append(
    reinterpret_cast<const char*>(identity.FileId.Identifier),
    static_cast<qsizetype>(sizeof(identity.FileId.Identifier)));
  return result;
}
#endif

[[nodiscard]] bool isVolumeRootParent(const std::filesystem::path& path)
{
  const std::filesystem::path parent = path.parent_path();
  const std::filesystem::path root = path.root_path();
  return !parent.empty() && !root.empty() && parent.lexically_normal() == root.lexically_normal();
}

#ifdef _WIN32
void appendKnownFolderBasenames(std::vector<std::wstring>& names)
{
  const std::array<KNOWNFOLDERID, 4> ids{
    FOLDERID_Windows,
    FOLDERID_ProgramFiles,
    FOLDERID_ProgramFilesX86,
    FOLDERID_ProgramData,
  };
  for (const KNOWNFOLDERID& id : ids)
  {
    PWSTR pathText = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &pathText)) || pathText == nullptr)
    {
      continue;
    }
    const std::filesystem::path path(pathText);
    CoTaskMemFree(pathText);
    if (!isVolumeRootParent(path))
    {
      continue;
    }
    const std::wstring basename = path.filename().native();
    if (basename.empty()
        || std::ranges::any_of(names, [&](const std::wstring& existing) {
             return equalInsensitive(existing, basename);
           }))
    {
      continue;
    }
    names.push_back(basename);
  }
}
#endif

[[nodiscard]] std::vector<std::wstring> makeProtectedNames()
{
  std::vector<std::wstring> names;
  names.reserve(kStaticProtectedNames.size() + 4U);
  for (const std::wstring_view name : kStaticProtectedNames)
  {
    names.emplace_back(name);
  }
#ifdef _WIN32
  appendKnownFolderBasenames(names);
#endif
  return names;
}

void skipSeparators(std::wstring_view& path) noexcept
{
  while (!path.empty() && separator(path.front()))
  {
    path.remove_prefix(1U);
  }
}

[[nodiscard]] bool consumeComponent(
  std::wstring_view& path, std::wstring_view* component) noexcept
{
  skipSeparators(path);
  if (path.empty())
  {
    return false;
  }
  const std::size_t end = path.find_first_of(L"\\/");
  *component = path.substr(0U, end);
  if (end == std::wstring_view::npos)
  {
    path = {};
  }
  else
  {
    path.remove_prefix(end);
  }
  return !component->empty();
}

[[nodiscard]] bool driveRootPrefix(const std::wstring_view path) noexcept
{
  return path.size() >= 3U
         && ((path[0] >= L'A' && path[0] <= L'Z')
             || (path[0] >= L'a' && path[0] <= L'z'))
         && path[1] == L':' && separator(path[2]);
}

[[nodiscard]] std::optional<std::wstring_view> uncRemainder(
  std::wstring_view path) noexcept
{
  std::wstring_view server;
  std::wstring_view share;
  if (!consumeComponent(path, &server) || !consumeComponent(path, &share))
  {
    return std::nullopt;
  }
  skipSeparators(path);
  return path;
}

[[nodiscard]] std::optional<std::wstring_view> rootRelativeRemainder(
  std::wstring_view path) noexcept
{
  if (path.empty())
  {
    return std::nullopt;
  }

  // Parse the namespace prefix without changing the path the caller was authorized for. Accept both
  // Win32 extended forms, because a saved path may use either.
  if (path.size() >= 4U && separator(path[0]) && separator(path[1])
      && (path[2] == L'?' || path[2] == L'.') && separator(path[3]))
  {
    path.remove_prefix(4U);
    if (path.size() > 3U && startsWithInsensitive(path, L"UNC") && separator(path[3]))
    {
      path.remove_prefix(4U);
      return uncRemainder(path);
    }
    if (driveRootPrefix(path))
    {
      path.remove_prefix(3U);
      skipSeparators(path);
      return path;
    }

    // Volume GUID roots have no drive letter. Only check the shape here. The no-follow
    // authorization that comes next has to prove that the volume exists and is the one the user
    // configured.
    const std::size_t rootEnd = path.find_first_of(L"\\/");
    const std::wstring_view rootName = path.substr(0U, rootEnd);
    if (rootName.size() > 8U && startsWithInsensitive(rootName, L"Volume{")
        && rootName.back() == L'}' && rootEnd != std::wstring_view::npos)
    {
      path.remove_prefix(rootEnd);
      skipSeparators(path);
      return path;
    }
    return std::nullopt;
  }

  if (driveRootPrefix(path))
  {
    path.remove_prefix(3U);
    skipSeparators(path);
    return path;
  }
  if (path.size() >= 2U && separator(path[0]) && separator(path[1]))
  {
    path.remove_prefix(2U);
    return uncRemainder(path);
  }
  return std::nullopt;
}

[[nodiscard]] std::wstring_view firstNormalizedComponent(std::wstring_view path)
{
  std::vector<std::wstring_view> components;
  while (!path.empty())
  {
    std::wstring_view component;
    if (!consumeComponent(path, &component))
    {
      break;
    }
    if (component == L".")
    {
      continue;
    }
    if (component == L"..")
    {
      if (!components.empty())
      {
        components.pop_back();
      }
      continue;
    }
    components.push_back(component);
  }
  return components.empty() ? std::wstring_view{} : components.front();
}

}  // namespace

const QStringList& intrinsicApplicationDirectoryPrefixes()
{
  static QStringList directories;
  static std::once_flag initialized;
  // Low-level tests and schema tools can get here before a QCoreApplication exists. Don't use up
  // the one-time initialization then, because the application directory isn't known yet.
  if (QCoreApplication::instance() == nullptr)
  {
    return directories;
  }
  std::call_once(initialized, []() {
    QStringList result;
    const QFileInfo applicationDirectory(QCoreApplication::applicationDirPath());
    const auto appendUnique = [&result](QString path) {
      path = cleanComparableApplicationPath(std::move(path));
      if (path.isEmpty())
      {
        return;
      }
      const bool duplicate = std::ranges::any_of(result, [&](const QString& existing) {
        return existing.compare(path, Qt::CaseInsensitive) == 0;
      });
      if (!duplicate)
      {
        result.push_back(std::move(path));
      }
    };
    appendUnique(applicationDirectory.absoluteFilePath());
    appendUnique(applicationDirectory.canonicalFilePath());
#ifdef _WIN32
    appendUnique(finalApplicationDirectoryPath(applicationDirectory.absoluteFilePath()));
    // A saved scope can use a DOS 8.3 path even when the application path is long-form. Add the
    // short aliases so mixed slash, case and short-path spellings are hidden without asking
    // authorization to open them.
    appendUnique(shortApplicationDirectoryPath(applicationDirectory.absoluteFilePath()));
    appendUnique(shortApplicationDirectoryPath(applicationDirectory.canonicalFilePath()));
    appendUnique(shortApplicationDirectoryPath(
      finalApplicationDirectoryPath(applicationDirectory.absoluteFilePath())));
#endif
    directories = std::move(result);
  });
  return directories;
}

std::string_view intrinsicPathPolicyVersionTag() noexcept
{
  return "intrinsic-windows-roots-and-app-directory-v1";
}

QByteArray intrinsicPathPolicyCompatibilityIdentity()
{
  QByteArray identity("application-directory=");
  for (const QString& directory : intrinsicApplicationDirectoryPrefixes())
  {
    identity += directory.toCaseFolded().toUtf8();
    identity += '\0';
  }
#ifdef _WIN32
  identity += QByteArrayLiteral("\0physical=");
  identity += applicationDirectoryPhysicalIdentity().toHex();
#endif
  return identity;
}

QString intrinsicProtectedPathSqlClause(
  const QString& pathExpression, const QStringList& applicationDirectoryPrefixes)
{
  // Tests that don't involve letters (separators, ':', '}', dot aliases, instr positions) read the
  // original spelling. Without ICU, lower() maps only ASCII A-Z and keeps every position, so the
  // results match with fewer lower() calls per row.
  const QString raw = QStringLiteral("replace(%1,char(92),'/')").arg(pathExpression);
  const QString normalized = QStringLiteral("lower(%1)").arg(raw);
  const QString serverRelative = QStringLiteral("instr(substr(%1,3),'/')").arg(raw);
  const QString shareStart = QStringLiteral("(3+%1)").arg(serverRelative);
  const QString shareRelative =
    QStringLiteral("instr(substr(%1,%2),'/')").arg(raw, shareStart);
  const auto firstComponent = [&](const QString& start) {
    return QStringLiteral("substr(%1,%2,instr(substr(%3,%2)||'/', '/')-1)")
      .arg(normalized, start, raw);
  };
  const auto quote = [](QString value) {
    value.replace(QLatin1Char('\''), QStringLiteral("''"));
    return QStringLiteral("'") + value + QStringLiteral("'");
  };

  // A normalized drive locator is C:/name/... (component starts at 4).  The
  // extended spelling is //?/C:/name/... (component starts at 8).
  const QString driveComponent = firstComponent(QStringLiteral("4"));
  const QString extendedDriveComponent = firstComponent(QStringLiteral("8"));
  // An ordinary UNC path is //server/share/name/... and the first child starts right after the
  // second separator. The arithmetic is done in SQLite so it works for any server and share length.
  const QString uncComponent = firstComponent(
    QStringLiteral("(3+%1+%2)").arg(serverRelative, shareRelative));
  // The extended UNC spelling is //?/UNC/server/share/name/... .
  const QString extendedUncServerRelative =
    QStringLiteral("instr(substr(%1,9),'/')").arg(raw);
  const QString extendedUncShareStart =
    QStringLiteral("(9+%1)").arg(extendedUncServerRelative);
  const QString extendedUncShareRelative =
    QStringLiteral("instr(substr(%1,%2),'/')")
      .arg(raw, extendedUncShareStart);
  const QString extendedUncComponent = firstComponent(
    QStringLiteral("(9+%1+%2)")
      .arg(extendedUncServerRelative, extendedUncShareRelative));
  // Volume GUID paths look like //?/Volume{GUID}/... (or the same with //./), so the first
  // component the user sees starts after the variable-length Volume{GUID} part. Go by structure
  // here, or a nested folder named System Volume Information would be mistaken for the protected
  // root folder.
  const QString extendedVolumeRootRelative =
    QStringLiteral("instr(substr(%1,5),'/')").arg(raw);
  const QString extendedVolumeComponent =
    firstComponent(QStringLiteral("(5+%1)").arg(extendedVolumeRootRelative));

  QStringList names;
  for (const std::wstring& protectedName : intrinsicProtectedRootDirectoryNames())
  {
    names.push_back(quote(QString::fromStdWString(protectedName).toLower()));
  }
  const QString component = QStringLiteral(
    "CASE "
    "WHEN substr(%8,2,1)=':' AND substr(%8,3,1)='/' THEN %2 "
    "WHEN substr(%1,1,8) IN ('//?/unc/','//./unc/') THEN %3 "
    "WHEN substr(%8,1,4) IN ('//?/','//./') "
    "AND lower(substr(%8,5,7))='volume{' "
    "AND %6 > 9 "
    "AND substr(%8,3+%6,1)='}' THEN %5 "
    "WHEN substr(%8,1,4) IN ('//?/','//./') THEN %4 "
    "WHEN substr(%8,1,2)='//' THEN %7 "
    "ELSE '' END")
                              .arg(normalized,
                                   driveComponent,
                                   extendedUncComponent,
                                   extendedDriveComponent,
                                   extendedVolumeComponent,
                                   extendedVolumeRootRelative,
                                   uncComponent,
                                   raw);
  QStringList protectedPredicates;
  // Scan publication stores canonical paths, but don't trust saved rows here: SQLite has no
  // portable way to resolve "." and ".." components. Treat a path with either one as ambiguous and
  // leave it out of readers and actions, so a saved alias can't expose a protected root. Paths
  // supplied by the user still get full normalization during native authorization.
  const QString dotAliasScan = QStringLiteral(
    "CASE WHEN substr(%1,1,4)='//./' THEN substr(%1,5) ELSE %1 END").arg(raw);
  protectedPredicates.push_back(
    QStringLiteral("(instr(%1,'/./')>0 OR instr(%1,'/../')>0 OR "
                   "substr(%1,-2,2)='/.' OR substr(%1,-3,3)='/..')")
      .arg(dotAliasScan));
  if (!names.isEmpty())
  {
    protectedPredicates.push_back(
      component + QStringLiteral(" IN (") + names.join(QStringLiteral(","))
      + QStringLiteral(")"));
  }
  for (const QString& applicationPrefix : applicationDirectoryPrefixes)
  {
    bool hasNonAsciiCase = false;
    const QString globPattern = dedup::buildCaseBlindSqlGlobPattern(
      applicationPrefix, /*normalizeSeparators=*/false, &hasNonAsciiCase);
    const QString comparablePath = QStringLiteral(
      "CASE "
      "WHEN substr(%1,1,8) IN ('//?/unc/','//./unc/') THEN '//'||substr(%1,9) "
      "WHEN substr(%2,1,4) IN ('//?/','//./') AND substr(%2,6,1)=':' THEN substr(%1,5) "
      "ELSE %1 END")
                                     .arg(normalized, raw);
    if (hasNonAsciiCase)
    {
      const QString quotedGlob = quote(globPattern);
      const QString quotedDescendantGlob = quote(globPattern + QStringLiteral("/*"));
      protectedPredicates.push_back(
        QStringLiteral("(%1 GLOB %2 OR %1 GLOB %3)")
          .arg(comparablePath, quotedGlob, quotedDescendantGlob));
    }
    else
    {
      const QString quotedApplicationDirectory =
        quote(dedup::asciiLowerForSql(applicationPrefix));
      protectedPredicates.push_back(
        QStringLiteral("(%1=%2 OR substr(%1,1,length(%2)+1)=%2||'/')")
          .arg(comparablePath, quotedApplicationDirectory));
    }
  }
  return protectedPredicates.isEmpty()
           ? QStringLiteral("1")
           : QStringLiteral("NOT (")
               + protectedPredicates.join(QStringLiteral(" OR ")) + QStringLiteral(")");
}

QString intrinsicProtectedPathSqlClause(const QString& pathExpression)
{
  return intrinsicProtectedPathSqlClause(pathExpression, intrinsicApplicationDirectoryPrefixes());
}

const std::vector<std::wstring>& intrinsicProtectedRootDirectoryNames()
{
  static const std::vector<std::wstring> names = makeProtectedNames();
  return names;
}

bool isIntrinsicProtectedRootDirectoryName(const std::wstring_view name) noexcept
{
  try
  {
    if (name.empty())
    {
      return false;
    }
    return std::ranges::any_of(
      intrinsicProtectedRootDirectoryNames(),
      [&](const std::wstring& protectedName) { return equalInsensitive(name, protectedName); });
  }
  catch (...)
  {
    // If memory ran out while building the known-folder set, treat the path as protected.
    return true;
  }
}

bool isIntrinsicProtectedRootPath(
  const std::wstring_view absolutePath,
  const bool resolveApplicationAliases) noexcept
{
  try
  {
    if (isApplicationDirectoryOrDescendant(absolutePath, resolveApplicationAliases))
    {
      return true;
    }
  }
  catch (...)
  {
    // If the protection boundary can't be normalized safely, treat the path as protected.
    return true;
  }
  const std::optional<std::wstring_view> remainder = rootRelativeRemainder(absolutePath);
  if (!remainder.has_value())
  {
    return false;
  }
  try
  {
    return isIntrinsicProtectedRootDirectoryName(firstNormalizedComponent(*remainder));
  }
  catch (...)
  {
    return true;
  }
}

bool isIntrinsicProtectedRootFilesystemPath(
  const std::filesystem::path& absolutePath,
  const bool resolveApplicationAliases) noexcept
{
  try
  {
#ifdef _WIN32
    return isIntrinsicProtectedRootPath(absolutePath.native(), resolveApplicationAliases);
#else
    return isIntrinsicProtectedRootPath(absolutePath.wstring(), resolveApplicationAliases);
#endif
  }
  catch (...)
  {
    return true;
  }
}

}  // namespace dedup
