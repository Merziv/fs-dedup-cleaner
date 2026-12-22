#pragma once

#include <cstdint>
#include <filesystem>
#include <QtCore/QStringList>
#include <string>
#include <string_view>
#include <vector>

class QByteArray;
class QString;

namespace dedup {

// Intrinsic exclusions are part of the application safety contract rather
// than user configuration.  Keep this version in every configuration digest
// so a future policy expansion cannot resume an old scan under weaker rules.
inline constexpr std::uint32_t kIntrinsicPathPolicyVersion = 1U;

// The returned tag is stable and suitable for inclusion in a configuration or
// scan compatibility digest.  It intentionally does not contain machine
// specific known-folder paths.
[[nodiscard]] std::string_view intrinsicPathPolicyVersionTag() noexcept;

// Process-stable identity for machine-specific intrinsic protection.  It
// includes the canonical application directory and, on Windows, its
// no-follow physical directory identity when that proof is available.  Scan
// and verification digests include this value so relocating the executable
// cannot resume work under a stale protection boundary.
[[nodiscard]] QByteArray intrinsicPathPolicyCompatibilityIdentity();

// Lexical and physical aliases of the running application's directory.  A
// repository junction or other ancestor reparse point can make both aliases
// independently reachable from configured roots; every returned prefix is
// therefore protected recursively.
[[nodiscard]] const QStringList& intrinsicApplicationDirectoryPrefixes();

// Returns the exact root-directory basenames protected by this policy.  The
// static Windows names are always present; root-level basenames discovered via
// Windows known-folder APIs are added on Windows when available.  The result
// is process-stable and never contains a path below a volume root.
[[nodiscard]] const std::vector<std::wstring>& intrinsicProtectedRootDirectoryNames();

[[nodiscard]] bool isIntrinsicProtectedRootDirectoryName(std::wstring_view name) noexcept;

// True when the first directory below a drive/UNC volume root has a protected
// basename, or when the path is the running application's directory (or one
// of its descendants). Nested lookalikes are intentionally not protected.
[[nodiscard]] bool isIntrinsicProtectedRootPath(
  std::wstring_view absolutePath,
  bool resolveApplicationAliases = false) noexcept;
[[nodiscard]] bool isIntrinsicProtectedRootFilesystemPath(
  const std::filesystem::path& absolutePath,
  bool resolveApplicationAliases = false) noexcept;

// Returns a SQLite expression that is true for paths which are not directly
// below one of the protected volume-root directory names.  Keeping this
// expression beside the native policy prevents bounded SQL readers from
// selecting a protected row before applying LIMIT and thereby starving
// actionable work behind it.  Rows containing explicit dot components are
// conservatively excluded as ambiguous aliases because the SQLite expression
// cannot perform the native component-stack normalization.
[[nodiscard]] QString intrinsicProtectedPathSqlClause(const QString& pathExpression);
[[nodiscard]] QString intrinsicProtectedPathSqlClause(
  const QString& pathExpression, const QStringList& applicationDirectoryPrefixes);

}  // namespace dedup
