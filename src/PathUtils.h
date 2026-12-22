#pragma once

#include "WindowsLocator.h"

#include <QtCore/QByteArray>
#include <QtCore/QByteArrayView>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QStringView>
#include <cstdint>
#include <expected>
#include <optional>

namespace dedup {

enum class LocalFileState : std::uint8_t
{
  MissingOrNotRegularFile,
  RegularFile,
  CloudPlaceholder,
  Unknown,
};

struct ScopeLikeFilter
{
  QString clause;
  QStringList values;
};

struct SplitCanonicalFilePath
{
  QString dirPath;
  QByteArray dirKey;
  QString leafName;
};

struct SplitBinaryPathKey
{
  QByteArray dirKey;
  QString leafName;
};

struct DirectoryPrefixRange
{
  QByteArray prefix;
  QByteArray upper;
};

struct CompactMembershipKey
{
  QString dirKey;
  QByteArray leafHash;
};

[[nodiscard]] QString normalizePathForCompare(const QString& path);
// Normalized text key (see normalizePathForCompare) for lexical comparisons
// such as detecting locators that differ only by letter case. Durable
// discovery state uses binaryPathKeyForDatabase so case-sensitive identities do
// not collide.
[[nodiscard]] QString pathKeyForDatabase(const QString& path);
[[nodiscard]] std::expected<QByteArray, PathSyntaxError> binaryPathKeyForDatabase(QStringView path);
[[nodiscard]] std::optional<SplitCanonicalFilePath> splitCanonicalFilePath(QStringView path);
[[nodiscard]] std::optional<SplitBinaryPathKey> splitBinaryPathKey(QByteArrayView pathKey);
[[nodiscard]] QByteArray composeBinaryPathKey(QByteArrayView dirKey, QStringView leafName);
[[nodiscard]] std::optional<DirectoryPrefixRange> directoryKeyRangeForScopeKey(
  QByteArrayView scopePathKey);
[[nodiscard]] std::optional<DirectoryPrefixRange> directoryKeyRangeForScopePath(
  QStringView scopePath);
[[nodiscard]] CompactMembershipKey compactMembershipKeyForPathKey(QByteArrayView pathKey);
[[nodiscard]] QString normalizeScopePrefixForCompare(const QString& path);
[[nodiscard]] bool pathContains(const QString& parentPath, const QString& childPath);
[[nodiscard]] LocalFileState localFileStateForCacheProbe(const QString& path);
[[nodiscard]] QString asciiLowerForSql(QStringView text);
[[nodiscard]] QString buildCaseBlindSqlGlobPattern(
  QStringView text, bool normalizeSeparators, bool* hasNonAsciiCaseOut = nullptr);
[[nodiscard]] QString escapeSqlLikePattern(const QString& value);
[[nodiscard]] ScopeLikeFilter buildScopeLikeFilter(
  const QStringList& scopes, QStringView columnExpression = u"path");

}  // namespace dedup
