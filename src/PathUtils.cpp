#include "PathUtils.h"

#include "FileIdentity.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <limits>

#ifdef Q_OS_WIN
#include <qt_windows.h>

#ifndef FILE_ATTRIBUTE_RECALL_ON_OPEN
#define FILE_ATTRIBUTE_RECALL_ON_OPEN 0x00040000
#endif

#ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000
#endif
#endif

namespace dedup {

QString normalizePathForCompare(const QString& path)
{
  const auto locator = parseWindowsAbsoluteLocator(path);
  if (!locator)
  {
    return {};
  }
  QString comparison = locator->lexical();
#ifdef Q_OS_WIN
  comparison = comparison.toLower();
#endif
  return comparison;
}

QString pathKeyForDatabase(const QString& path)
{
  return normalizePathForCompare(path);
}

std::expected<QByteArray, PathSyntaxError> binaryPathKeyForDatabase(QStringView path)
{
  const auto locator = parseWindowsAbsoluteLocator(path);
  if (!locator)
  {
    return std::unexpected(locator.error());
  }
  return locator->binaryKey();
}

std::optional<SplitCanonicalFilePath> splitCanonicalFilePath(QStringView path)
{
  if (path.isEmpty() || path.endsWith(QLatin1Char('/')) || path.endsWith(QLatin1Char('\\')))
  {
    return std::nullopt;
  }
  const auto locator = parseWindowsAbsoluteLocator(path);
  if (!locator)
  {
    return std::nullopt;
  }
  const QString& lexical = locator->lexical();
  const qsizetype lastSlash = lexical.lastIndexOf(QLatin1Char('/'));
  if (lastSlash < 0 || lastSlash + 1 >= lexical.size())
  {
    return std::nullopt;
  }
  if (locator->kind() == NormalizedLocator::Kind::Drive)
  {
    if (lastSlash < 2)
    {
      return std::nullopt;
    }
  }
  else
  {
    const qsizetype shareSlash = lexical.indexOf(QLatin1Char('/'), 2);
    if (shareSlash < 0)
    {
      return std::nullopt;
    }
    const qsizetype rootEndSlash = lexical.indexOf(QLatin1Char('/'), shareSlash + 1);
    if (rootEndSlash < 0 || lastSlash < rootEndSlash)
    {
      return std::nullopt;
    }
  }
  const QByteArray binaryKey = locator->binaryKey();
  const qsizetype dirKeyLength = 4 + (lastSlash + 1) * 2;
  if (binaryKey.size() <= dirKeyLength)
  {
    return std::nullopt;
  }
  return SplitCanonicalFilePath{
    lexical.left(lastSlash + 1),
    binaryKey.first(dirKeyLength),
    lexical.sliced(lastSlash + 1)};
}

std::optional<SplitBinaryPathKey> splitBinaryPathKey(QByteArrayView pathKey)
{
  constexpr qsizetype kHeaderBytes = 4;
  if (
    pathKey.size() < 12 || pathKey[0] != 'W' || pathKey[1] != 'L'
    || static_cast<unsigned char>(pathKey[2]) != 1U
    || ((pathKey.size() - kHeaderBytes) % 2) != 0)
  {
    return std::nullopt;
  }
  const unsigned char kind = static_cast<unsigned char>(pathKey[3]);
  if (kind != 1U && kind != 2U)
  {
    return std::nullopt;
  }

  qsizetype lastSlashOffset = -1;
  qsizetype slashCount = 0;
  qsizetype slashCountAtLastSlash = 0;
  for (qsizetype offset = kHeaderBytes; offset + 1 < pathKey.size(); offset += 2)
  {
    const ushort unit = static_cast<ushort>(
      static_cast<unsigned char>(pathKey[offset])
      | (static_cast<unsigned char>(pathKey[offset + 1]) << 8U));
    if (unit == 0)
    {
      return std::nullopt;
    }
    if (unit == u'/')
    {
      ++slashCount;
      lastSlashOffset = offset;
      slashCountAtLastSlash = slashCount;
    }
  }
  if (lastSlashOffset < kHeaderBytes || lastSlashOffset + 2 >= pathKey.size())
  {
    return std::nullopt;
  }
  const qsizetype lastSlashUnitIndex = (lastSlashOffset - kHeaderBytes) / 2;
  if (kind == 1U)
  {
    if (lastSlashUnitIndex < 2)
    {
      return std::nullopt;
    }
  }
  else if (slashCountAtLastSlash < 4)
  {
    return std::nullopt;
  }

  const qsizetype dirKeyLength = lastSlashOffset + 2;
  QString leafName;
  leafName.reserve((pathKey.size() - dirKeyLength) / 2);
  for (qsizetype offset = dirKeyLength; offset + 1 < pathKey.size(); offset += 2)
  {
    const ushort unit = static_cast<ushort>(
      static_cast<unsigned char>(pathKey[offset])
      | (static_cast<unsigned char>(pathKey[offset + 1]) << 8U));
    if (QChar::isHighSurrogate(unit))
    {
      if (offset + 3 >= pathKey.size())
      {
        return std::nullopt;
      }
      const ushort nextUnit = static_cast<ushort>(
        static_cast<unsigned char>(pathKey[offset + 2])
        | (static_cast<unsigned char>(pathKey[offset + 3]) << 8U));
      if (!QChar::isLowSurrogate(nextUnit))
      {
        return std::nullopt;
      }
      leafName.append(QChar(unit));
      leafName.append(QChar(nextUnit));
      offset += 2;
      continue;
    }
    if (QChar::isLowSurrogate(unit))
    {
      return std::nullopt;
    }
    leafName.append(QChar(unit));
  }
  if (leafName.isEmpty())
  {
    return std::nullopt;
  }
  return SplitBinaryPathKey{QByteArray(pathKey.data(), dirKeyLength), std::move(leafName)};
}

QByteArray composeBinaryPathKey(QByteArrayView dirKey, QStringView leafName)
{
  QByteArray key;
  key.reserve(dirKey.size() + leafName.size() * 2);
  key.append(dirKey.data(), dirKey.size());
  for (const QChar character : leafName)
  {
    const ushort codeUnit = character.unicode();
    key.append(static_cast<char>(codeUnit & 0xffU));
    key.append(static_cast<char>((codeUnit >> 8U) & 0xffU));
  }
  return key;
}

std::optional<DirectoryPrefixRange> directoryKeyRangeForScopeKey(QByteArrayView scopePathKey)
{
  if (
    scopePathKey.size() < 6 || (scopePathKey.size() % 2) != 0 || scopePathKey[0] != 'W'
    || scopePathKey[1] != 'L' || static_cast<unsigned char>(scopePathKey[2]) != 1U)
  {
    return std::nullopt;
  }
  const unsigned char kind = static_cast<unsigned char>(scopePathKey[3]);
  if (kind != 1U && kind != 2U)
  {
    return std::nullopt;
  }
  QByteArray prefix(scopePathKey.data(), scopePathKey.size());
  if (
    prefix.size() < 2 || prefix.at(prefix.size() - 2) != '/' || prefix.at(prefix.size() - 1) != '\0')
  {
    prefix.append('/');
    prefix.append('\0');
  }
  QByteArray upper = prefix;
  bool advanced = false;
  for (qsizetype index = upper.size() - 1; index >= 0; --index)
  {
    const unsigned char value = static_cast<unsigned char>(upper.at(index));
    if (value != 0xffU)
    {
      upper[index] = static_cast<char>(value + 1U);
      upper.truncate(index + 1);
      advanced = true;
      break;
    }
  }
  if (!advanced)
  {
    return std::nullopt;
  }
  return DirectoryPrefixRange{std::move(prefix), std::move(upper)};
}

std::optional<DirectoryPrefixRange> directoryKeyRangeForScopePath(QStringView scopePath)
{
  const auto key = binaryPathKeyForDatabase(scopePath);
  if (!key)
  {
    return std::nullopt;
  }
  return directoryKeyRangeForScopeKey(*key);
}

CompactMembershipKey compactMembershipKeyForPathKey(QByteArrayView pathKey)
{
  const auto nonNullText = [](const QString& value) {
    return value.isNull() ? QString::fromLatin1("", 0) : value;
  };
  if (
    pathKey.size() >= 6 && (pathKey.size() % 2) == 0 && pathKey[0] == 'W' && pathKey[1] == 'L'
    && static_cast<unsigned char>(pathKey[2]) == 1U)
  {
    const int kind = static_cast<unsigned char>(pathKey[3]);
    const qsizetype charCount = (pathKey.size() - 4) / 2;
    QString lexical(charCount, Qt::Uninitialized);
    for (qsizetype index = 0; index < charCount; ++index)
    {
      const ushort lo = static_cast<unsigned char>(pathKey[4 + index * 2]);
      const ushort hi = static_cast<unsigned char>(pathKey[4 + index * 2 + 1]);
      lexical[index] = QChar(static_cast<ushort>(lo | (hi << 8U)));
    }
    const qsizetype lastSlash = lexical.lastIndexOf(QLatin1Char('/'));
    bool canSplit = false;
    QString dirPart;
    QString leafPart;
    if (kind == 1)
    {
      if (lastSlash >= 2 && lastSlash + 1 < lexical.size())
      {
        dirPart = (lastSlash == 2 && lexical.at(1) == QLatin1Char(':'))
          ? lexical.left(3)
          : lexical.left(lastSlash);
        leafPart = lexical.mid(lastSlash + 1);
        canSplit = true;
      }
    }
    else if (kind == 2)
    {
      const qsizetype firstSlashAfterHost = lexical.indexOf(QLatin1Char('/'), 2);
      if (
        firstSlashAfterHost > 2 && lastSlash > firstSlashAfterHost
        && lastSlash + 1 < lexical.size())
      {
        dirPart = lexical.left(lastSlash);
        leafPart = lexical.mid(lastSlash + 1);
        canSplit = true;
      }
    }
    if (canSplit)
    {
      return CompactMembershipKey{
        nonNullText(QStringLiteral("WL1:%1:%2").arg(kind).arg(dirPart)),
        QCryptographicHash::hash(
          QByteArrayLiteral("LEAF:") + leafPart.toUtf8(), QCryptographicHash::Sha256)
          .left(16)};
    }
  }
  return CompactMembershipKey{
    nonNullText(QString{}),
    QCryptographicHash::hash(
      QByteArrayLiteral("RAW:") + QByteArray(pathKey.data(), pathKey.size()),
      QCryptographicHash::Sha256)
      .left(16)};
}

QString normalizeScopePrefixForCompare(const QString& path)
{
  QString normalized = normalizePathForCompare(path);
  if (!normalized.isEmpty() && !normalized.endsWith(QLatin1Char('/')))
  {
    normalized += QLatin1Char('/');
  }
  return normalized;
}

bool pathContains(const QString& parentPath, const QString& childPath)
{
  const QString parent = normalizeScopePrefixForCompare(parentPath);
  const QString child = normalizeScopePrefixForCompare(childPath);
  return !parent.isEmpty() && !child.isEmpty() && child.startsWith(parent, Qt::CaseSensitive);
}

LocalFileState localFileStateForCacheProbe(const QString& path)
{
  if (path.isEmpty())
  {
    return LocalFileState::MissingOrNotRegularFile;
  }

#ifdef Q_OS_WIN
  const auto locator = parseWindowsAbsoluteLocator(path);
  const QString nativePath = locator ? locator->nativeText() : QDir::toNativeSeparators(path);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  const auto* widePath = reinterpret_cast<LPCWSTR>(nativePath.utf16());
  const DWORD attributes = GetFileAttributesW(widePath);
  if (attributes == INVALID_FILE_ATTRIBUTES)
  {
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
    {
      return LocalFileState::MissingOrNotRegularFile;
    }
    return LocalFileState::Unknown;
  }

  constexpr DWORD kCloudPlaceholderAttributes =
    FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS;
  if ((attributes & kCloudPlaceholderAttributes) != 0U)
  {
    return LocalFileState::CloudPlaceholder;
  }
  if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U)
  {
    if (!nativePath.endsWith(QLatin1Char('\\')))
    {
      WIN32_FIND_DATAW findData{};
      const HANDLE findHandle = FindFirstFileExW(
        widePath, FindExInfoBasic, &findData, FindExSearchNameMatch, nullptr, 0);
      if (findHandle != INVALID_HANDLE_VALUE)
      {
        FindClose(findHandle);
        if (isCloudReparseTag(static_cast<ReparseTag>(findData.dwReserved0)))
        {
          return LocalFileState::CloudPlaceholder;
        }
      }
      else
      {
        const DWORD findError = GetLastError();
        if (findError == ERROR_FILE_NOT_FOUND || findError == ERROR_PATH_NOT_FOUND)
        {
          return LocalFileState::MissingOrNotRegularFile;
        }
        return LocalFileState::Unknown;
      }
    }
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0U)
    {
      return LocalFileState::MissingOrNotRegularFile;
    }
    return LocalFileState::Unknown;
  }
  if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0U)
  {
    return LocalFileState::MissingOrNotRegularFile;
  }

  return LocalFileState::RegularFile;
#else
  const QFileInfo fileInfo(path);
  if (fileInfo.exists() && fileInfo.isFile())
  {
    return LocalFileState::RegularFile;
  }
  return LocalFileState::MissingOrNotRegularFile;
#endif
}

QString asciiLowerForSql(QStringView text)
{
  QString lowered = text.toString();
  for (QChar& character : lowered)
  {
    const ushort unit = character.unicode();
    if (unit >= u'A' && unit <= u'Z')
    {
      character = QChar(static_cast<ushort>(unit + (u'a' - u'A')));
    }
  }
  return lowered;
}

QString escapeSqlLikePattern(const QString& value)
{
  QString escaped;
  escaped.reserve(value.size());

  for (const QChar character : value)
  {
    if (
      character == QLatin1Char('\\') || character == QLatin1Char('%')
      || character == QLatin1Char('_'))
    {
      escaped += QLatin1Char('\\');
    }
    escaped += character;
  }

  return escaped;
}

QString prefixRangeUpperBound(QString value)
{
  for (qsizetype index = value.size() - 1; index >= 0; --index)
  {
    const ushort character = value.at(index).unicode();
    if (character < std::numeric_limits<ushort>::max())
    {
      value.replace(index, 1, QChar(static_cast<ushort>(character + 1U)));
      value.truncate(index + 1);
      return value;
    }
  }

  return {};
}

namespace {

// Folded value -> every code point that folds to it (built once). Final sigma,
// the micro sign and similar letters are not reachable from their partners by
// QChar's upper/lower mappings, only through this reverse fold.
const QMultiHash<char32_t, char32_t>& caseFoldMembers()
{
  static const QMultiHash<char32_t, char32_t> members = [] {
    QMultiHash<char32_t, char32_t> table;
    for (char32_t codePoint = char32_t{0x80}; codePoint < char32_t{0x20000}; ++codePoint)
    {
      const char32_t folded = QChar::toCaseFolded(codePoint);
      if (folded != codePoint)
      {
        table.insert(folded, codePoint);
      }
    }
    return table;
  }();
  return members;
}

}  // namespace

QString buildCaseBlindSqlGlobPattern(
  QStringView text, bool normalizeSeparators, bool* hasNonAsciiCaseOut)
{
  const QString separatorClass = QStringLiteral("[/\\]");
  QString globPattern;
  globPattern.reserve(text.size() * 2);
  bool hasNonAsciiCase = false;

  for (const uint unit : text.toString().toUcs4())
  {
    const char32_t codePoint = static_cast<char32_t>(unit);
    if (normalizeSeparators && (codePoint == U'/' || codePoint == U'\\'))
    {
      globPattern += separatorClass;
    }
    else if (codePoint == U'*' || codePoint == U'?' || codePoint == U'[')
    {
      // GLOB has no ESCAPE clause; a one-letter class is a literal.
      globPattern += QLatin1Char('[');
      globPattern += QChar(static_cast<char16_t>(codePoint));
      globPattern += QLatin1Char(']');
    }
    else if (codePoint < char32_t{0x80})
    {
      globPattern += QChar(static_cast<char16_t>(codePoint)).toLower();
    }
    else
    {
      const char32_t folded = QChar::toCaseFolded(codePoint);
      QList<char32_t> forms{codePoint};
      for (const char32_t form :
           {QChar::toLower(codePoint), QChar::toUpper(codePoint),
            QChar::toTitleCase(codePoint), folded})
      {
        // NTFS never pairs a non-ASCII letter with an ASCII one (dotted I and i,
        // Kelvin sign and k, long s and s are different names), so no ASCII form
        // joins a class.
        if (form >= char32_t{0x80} && !forms.contains(form))
        {
          forms.push_back(form);
        }
      }
      for (const char32_t member : caseFoldMembers().values(folded))
      {
        if (member >= char32_t{0x80} && !forms.contains(member))
        {
          forms.push_back(member);
        }
      }
      const bool cased = forms.size() > 1;
      hasNonAsciiCase = hasNonAsciiCase || cased;
      if (cased)
      {
        globPattern += QLatin1Char('[');
      }
      for (const char32_t form : std::as_const(forms))
      {
        globPattern += QString::fromUcs4(&form, 1);
      }
      if (cased)
      {
        globPattern += QLatin1Char(']');
      }
    }
  }

  if (hasNonAsciiCaseOut != nullptr)
  {
    *hasNonAsciiCaseOut = hasNonAsciiCase;
  }
  return globPattern;
}

ScopeLikeFilter buildScopeLikeFilter(const QStringList& scopes, QStringView columnExpression)
{
  ScopeLikeFilter filter;
  if (scopes.isEmpty())
  {
    return filter;
  }
  const QString column =
    columnExpression.isEmpty() ? QStringLiteral("path") : columnExpression.toString();

  QStringList terms;
  terms.reserve(scopes.size() * 2);
  filter.values.reserve(scopes.size() * 2);

  for (const QString& scopePath : scopes)
  {
#ifdef Q_OS_WIN
    const auto locator = parseWindowsAbsoluteLocator(scopePath);
    if (!locator)
    {
      continue;
    }

    // Lowercase ASCII only for the LIKE prefixes: bare path LIKE equals
    // LOWER(path) LIKE because SQLite LIKE folds ASCII case itself (never
    // enable PRAGMA case_sensitive_like on these connections). Avoiding
    // QString::toLower() here keeps U+212A (Kelvin sign) and U+0130 (dotted
    // capital I) intact instead of folding them to ASCII "k" / "i\u0307",
    // which would miss the real NTFS folder and cross-match ASCII siblings.
    QString asciiLowerPrefix = asciiLowerForSql(locator->lexical());
    if (!asciiLowerPrefix.endsWith(QLatin1Char('/')))
    {
      asciiLowerPrefix += QLatin1Char('/');
    }

    const QString slashPattern = escapeSqlLikePattern(asciiLowerPrefix) + QLatin1Char('%');
    terms.push_back(QStringLiteral("%1 LIKE ? ESCAPE '\\'").arg(column));
    filter.values.push_back(slashPattern);

    QString backslashPrefix = asciiLowerPrefix;
    backslashPrefix.replace(QLatin1Char('/'), QLatin1Char('\\'));
    const QString backslashPattern = escapeSqlLikePattern(backslashPrefix) + QLatin1Char('%');
    if (backslashPattern != slashPattern)
    {
      terms.push_back(QStringLiteral("%1 LIKE ? ESCAPE '\\'").arg(column));
      filter.values.push_back(backslashPattern);
    }

    // SQLite LOWER(), LIKE and GLOB fold ASCII only (Qt's SQLite has no ICU), so
    // the ASCII-lowered LIKE prefix matches only the configured case of any
    // non-ASCII letter. A scope with a cased non-ASCII letter also gets one GLOB
    // term on the ASCII-lowered path where each such letter is a class of its
    // non-ASCII simple case forms (Unicode defines no cased letters above
    // U+1FFFF). Letters whose only Unicode partner is ASCII (U+212A Kelvin sign,
    // U+017F long s, U+0130 dotted I) keep their literal code point in LIKE and
    // get no ASCII partner in GLOB because NTFS ($UpCase) treats them as
    // distinct names from k/s/i; multi-letter foldings (U+00DF sharp s vs "ss")
    // are likewise distinct on NTFS and cannot be expressed in a single-character
    // GLOB class (U+00DF and U+1E9E already share a class). Included and excluded
    // scopes are built here alike, so both sides are case-blind on the same
    // letters and a wider included term always meets an equally wide exclusion.
    // An ASCII scope gets no extra term.
    const QString separatorClass = QStringLiteral("[/\\]");
    bool hasNonAsciiCase = false;
    QString globPattern =
      buildCaseBlindSqlGlobPattern(locator->lexical(), /*normalizeSeparators=*/true, &hasNonAsciiCase);
    if (hasNonAsciiCase)
    {
      if (!globPattern.endsWith(separatorClass))
      {
        globPattern += separatorClass;
      }
      globPattern += QLatin1Char('*');
      terms.push_back(QStringLiteral("LOWER(%1) GLOB ?").arg(column));
      filter.values.push_back(globPattern);
    }
#else
    const QString normalized = normalizeScopePrefixForCompare(scopePath);
    if (normalized.isEmpty())
    {
      continue;
    }
    const QString upperBound = prefixRangeUpperBound(normalized);
    if (upperBound.isEmpty())
    {
      terms.push_back(QStringLiteral("(%1 >= ?)").arg(column));
      filter.values.push_back(normalized);
    }
    else
    {
      terms.push_back(QStringLiteral("(%1 >= ? AND %1 < ?)").arg(column));
      filter.values.push_back(normalized);
      filter.values.push_back(upperBound);
    }
#endif
  }

  if (!terms.isEmpty())
  {
    filter.clause = QStringLiteral("(") + terms.join(QStringLiteral(" OR ")) + QStringLiteral(")");
  }
  return filter;
}

}  // namespace dedup
