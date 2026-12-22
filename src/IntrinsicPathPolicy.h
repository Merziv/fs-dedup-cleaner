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

// Intrinsic exclusions are a safety rule that users can't configure. The version goes into every
// configuration digest so an old scan can't resume under weaker rules after the policy grows.
inline constexpr std::uint32_t kIntrinsicPathPolicyVersion = 1U;

// Stable tag for configuration and scan compatibility digests. Doesn't include machine-specific
// known-folder paths.
[[nodiscard]] std::string_view intrinsicPathPolicyVersionTag() noexcept;

// Identifies this machine's intrinsic protection and doesn't change while the process runs. Covers
// the canonical application directory and, on Windows, its no-follow physical identity when
// available. Scan and verification digests include it so work can't resume under the old protection
// after the executable moves.
[[nodiscard]] QByteArray intrinsicPathPolicyCompatibilityIdentity();

// Path and physical aliases of the running application's directory. With a junction or another
// reparse point in an ancestor, both can be reachable from configured roots, so every prefix
// returned here is protected recursively.
[[nodiscard]] const QStringList& intrinsicApplicationDirectoryPrefixes();

// Names of the root directories this policy protects. Always includes the static Windows names,
// plus root-level names from the known-folder APIs when Windows provides them. Doesn't change while
// the process runs and never contains a path below a volume root.
[[nodiscard]] const std::vector<std::wstring>& intrinsicProtectedRootDirectoryNames();

[[nodiscard]] bool isIntrinsicProtectedRootDirectoryName(std::wstring_view name) noexcept;

// True when the first directory below a drive or UNC root has a protected name, or when the path is
// the running application's directory or anything below it. Nested folders with the same names are
// not protected.
[[nodiscard]] bool isIntrinsicProtectedRootPath(
  std::wstring_view absolutePath,
  bool resolveApplicationAliases = false) noexcept;
[[nodiscard]] bool isIntrinsicProtectedRootFilesystemPath(
  const std::filesystem::path& absolutePath,
  bool resolveApplicationAliases = false) noexcept;

// SQLite expression that is true for paths not directly below a protected volume-root directory.
// Filtering in SQL keeps protected rows from using up a LIMIT and starving the rows behind them.
// Rows with "." or ".." components are excluded too, because SQL can't normalize them the way the
// native code does.
[[nodiscard]] QString intrinsicProtectedPathSqlClause(const QString& pathExpression);
[[nodiscard]] QString intrinsicProtectedPathSqlClause(
  const QString& pathExpression, const QStringList& applicationDirectoryPrefixes);

}  // namespace dedup
