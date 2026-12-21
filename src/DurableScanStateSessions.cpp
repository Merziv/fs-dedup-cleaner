#include "DurableScanState.h"
#include "DurableScanStateInternal.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"

#include <QtCore/QByteArrayView>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QLoggingCategory>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
#include <QtCore/QVariant>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <limits>
#include <utility>

namespace dedup {
using namespace durable_scan_internal;

namespace {

constexpr qint64 kSupersededSessionGcWalBytesPerRow = 64LL * 1024LL;

enum class SupersededSessionGcPhase : int
{
  CompletionQueue = 0,
  CandidateMembership = 1,
  ChangeQueue = 2,
  FileSpool = 3,
  DiscoveryFiles = 4,
  Directories = 5,
  VolumeDeferrals = 6,
  VolumeAdmission = 7,
  Volumes = 8,
  Scopes = 9,
  Finished = 10,
};

constexpr qint64 supersededSessionGcWalBytesPerRow(
  const SupersededSessionGcPhase phase) noexcept
{
  switch (phase)
  {
    case SupersededSessionGcPhase::CandidateMembership:
      return 16LL * 1024LL;
    case SupersededSessionGcPhase::ChangeQueue:
      return 256LL * 1024LL;
    case SupersededSessionGcPhase::Directories:
      return 32LL * 1024LL;
    case SupersededSessionGcPhase::FileSpool:
    case SupersededSessionGcPhase::DiscoveryFiles:
      // A full-path frontier row may carry both a very long relative path
      // and its binary path key.  Deleting it dirties the table and the
      // full-path/compact uniqueness indexes, so keep the per-row charge
      // above the usual small-row estimate.  This is deliberately conservative
      // because WAL admission must fail closed before a large path fan-out can
      // breach the 16 MiB transaction budget.
      return 1LL * 1024LL * 1024LL;
    default:
      return kSupersededSessionGcWalBytesPerRow;
  }
}

struct SupersededSessionGcCursor
{
  SupersededSessionGcPhase phase = SupersededSessionGcPhase::CompletionQueue;
  qint64 numeric = 0;
  QByteArray blob;
  bool blobCursor = false;
};

QString supersededSessionGcTableName(const SupersededSessionGcPhase phase)
{
  switch (phase)
  {
    case SupersededSessionGcPhase::CompletionQueue:
      return QStringLiteral("scan_directory_completion_queue");
    case SupersededSessionGcPhase::CandidateMembership:
      return QStringLiteral("scan_discovery_candidate_membership");
    case SupersededSessionGcPhase::ChangeQueue:
      return QStringLiteral("scan_change_queue");
    case SupersededSessionGcPhase::FileSpool:
      return QStringLiteral("scan_discovery_file_spool");
    case SupersededSessionGcPhase::DiscoveryFiles:
      return QStringLiteral("scan_discovery_files");
    case SupersededSessionGcPhase::Directories:
      return QStringLiteral("scan_discovery_dirs");
    case SupersededSessionGcPhase::VolumeDeferrals:
      return QStringLiteral("scan_discovery_volume_deferrals");
    case SupersededSessionGcPhase::VolumeAdmission:
      return QStringLiteral("scan_discovery_volume_admission");
    case SupersededSessionGcPhase::Volumes:
      return QStringLiteral("scan_discovery_volumes");
    case SupersededSessionGcPhase::Scopes:
      return QStringLiteral("scan_discovery_scopes");
    case SupersededSessionGcPhase::Finished:
      return QStringLiteral("finished");
  }
  return QStringLiteral("invalid");
}

const QByteArray& locatorOnlyVolumeSerial()
{
  static const QByteArray value(8, '\0');
  return value;
}

const QByteArray& locatorOnlyFileId()
{
  static const QByteArray value(16, '\0');
  return value;
}

bool hasLocatorOnlyIdentity(
  const int scopeKind, const QByteArray& volumeSerial, const QByteArray& fileId)
{
  return scopeKind == 1 && volumeSerial == locatorOnlyVolumeSerial()
         && fileId == locatorOnlyFileId();
}

bool validScopeSeedIdentity(const DiscoveryScopeSeed& scope)
{
  if (
    !validIdentity(scope.rootVolumeSerial, 8) || !validIdentity(scope.rootFileId, 16)
    || scope.scopeKind < 0 || scope.scopeKind > 1)
  {
    return false;
  }
  const bool hasSentinel =
    hasLocatorOnlyIdentity(scope.scopeKind, scope.rootVolumeSerial, scope.rootFileId);
  return scope.locatorOnly ? hasSentinel : !hasSentinel;
}

std::optional<QString> exclusionRelativeToIncludedScope(
  const QString& includedLocator, const QString& excludedLocator)
{
  const QString included = normalizePathForCompare(includedLocator);
  const QString excluded = normalizePathForCompare(excludedLocator);
  if (included.isEmpty() || excluded.isEmpty())
  {
    return std::nullopt;
  }
  if (pathContains(excluded, included))
  {
    // An exclusion equal to or above an included root retires the whole root.
    return QString{};
  }
  if (!pathContains(included, excluded))
  {
    return std::nullopt;
  }
  const QString prefix = normalizeScopePrefixForCompare(included);
  if (!excluded.startsWith(prefix, Qt::CaseSensitive))
  {
    return std::nullopt;
  }
  return excluded.sliced(prefix.size());
}

constexpr qsizetype kSqlInChunkSize = 500;

QString sqlPlaceholders(const qsizetype count)
{
  QString out;
  if (count <= 0)
  {
    return out;
  }
  out.reserve(count * 2 - 1);
  for (qsizetype index = 0; index < count; ++index)
  {
    if (index > 0)
    {
      out += QLatin1Char(',');
    }
    out += QLatin1Char('?');
  }
  return out;
}

bool hasNonAsciiCharacters(const QStringView text)
{
  return std::ranges::any_of(text, [](const QChar ch) { return ch.unicode() >= 0x80U; });
}

bool isStrictlyContainedInLocator(const QString& parentLocator, const QString& childLocator)
{
  const QString parent = normalizePathForCompare(parentLocator);
  const QString child = normalizePathForCompare(childLocator);
  return !parent.isEmpty() && !child.isEmpty() && parent != child && pathContains(parent, child);
}

bool isSwallowedByDesiredExclusion(
  const QString& existingLocator, const QHash<QByteArray, DiscoveryScopeSeed>& desiredExcluded)
{
  for (const DiscoveryScopeSeed& candidate : desiredExcluded)
  {
    if (isStrictlyContainedInLocator(candidate.locator, existingLocator))
    {
      return true;
    }
  }
  return false;
}

std::optional<QString> casePreservingRelativeToIncludedScope(
  const QString& includedLocator, const QString& excludedLocator)
{
  const auto parsedIncluded = parseWindowsAbsoluteLocator(QStringView(includedLocator));
  const auto parsedExcluded = parseWindowsAbsoluteLocator(QStringView(excludedLocator));
  if (!parsedIncluded || !parsedExcluded)
  {
    return std::nullopt;
  }
  const QString includedCmp = normalizePathForCompare(parsedIncluded->lexical());
  const QString excludedCmp = normalizePathForCompare(parsedExcluded->lexical());
  if (
    includedCmp.isEmpty() || excludedCmp.isEmpty() || includedCmp == excludedCmp
    || !pathContains(includedCmp, excludedCmp))
  {
    return std::nullopt;
  }
  QString lexicalPrefix = parsedIncluded->lexical();
  if (!lexicalPrefix.endsWith(QLatin1Char('/')))
  {
    lexicalPrefix += QLatin1Char('/');
  }
  const QString& excludedLexical = parsedExcluded->lexical();
  if (
    excludedLexical.size() > lexicalPrefix.size()
    && normalizePathForCompare(excludedLexical.left(lexicalPrefix.size())) == includedCmp)
  {
    return excludedLexical.sliced(lexicalPrefix.size());
  }
  const QStringList includedParts =
    parsedIncluded->lexical().split(QLatin1Char('/'), Qt::SkipEmptyParts);
  const QStringList excludedParts =
    excludedLexical.split(QLatin1Char('/'), Qt::SkipEmptyParts);
  if (excludedParts.size() <= includedParts.size())
  {
    return std::nullopt;
  }
  return excludedParts.sliced(includedParts.size()).join(QLatin1Char('/'));
}

#ifdef Q_OS_WIN
QString buildCaseInsensitiveExactGlobPattern(const QString& lexicalText)
{
  QString pattern;
  pattern.reserve(lexicalText.size() + 16);
  for (const uint unit : lexicalText.toUcs4())
  {
    const char32_t codePoint = static_cast<char32_t>(unit);
    if (codePoint == U'/' || codePoint == U'\\')
    {
      pattern += QLatin1Char('/');
    }
    else if (codePoint == U'*' || codePoint == U'?' || codePoint == U'[')
    {
      pattern += QLatin1Char('[');
      pattern += QChar(static_cast<char16_t>(codePoint));
      pattern += QLatin1Char(']');
    }
    else if (codePoint < char32_t{0x80})
    {
      pattern += QChar(static_cast<char16_t>(codePoint)).toLower();
    }
    else
    {
      const char32_t folded = QChar::toCaseFolded(codePoint);
      QVector<char32_t> forms{codePoint};
      for (const char32_t form :
           {QChar::toLower(codePoint), QChar::toUpper(codePoint),
            QChar::toTitleCase(codePoint), folded})
      {
        if (form >= char32_t{0x80} && !forms.contains(form))
        {
          forms.push_back(form);
        }
      }
      if (forms.size() > 1)
      {
        pattern += QLatin1Char('[');
        for (const char32_t form : std::as_const(forms))
        {
          pattern += QString::fromUcs4(&form, 1);
        }
        pattern += QLatin1Char(']');
      }
      else
      {
        pattern += QString::fromUcs4(&codePoint, 1);
      }
    }
  }
  return pattern;
}
#endif

QByteArray computeBinaryDescendantPrefix(const NormalizedLocator& parsed)
{
  QByteArray prefix = parsed.binaryKey();
  if (!parsed.lexical().endsWith(QLatin1Char('/')))
  {
    prefix.append('/');
    prefix.append('\0');
  }
  return prefix;
}

std::optional<QByteArray> computeBinaryRangeUpper(QByteArray prefix)
{
  qsizetype upperIndex = prefix.size() - 1;
  while (
    upperIndex >= 0 && static_cast<unsigned char>(prefix.at(upperIndex)) == 0xffU)
  {
    --upperIndex;
  }
  if (upperIndex < 0)
  {
    return std::nullopt;
  }
  prefix[upperIndex] = static_cast<char>(
    static_cast<unsigned char>(prefix.at(upperIndex)) + 1U);
  prefix.truncate(upperIndex + 1);
  return prefix;
}

struct ExcludedRelativeTarget
{
  int scopeOrdinal = 0;
  QString scopeLocator;
  QString normalizedRelative;
  QString escapedLikePrefix;
};

struct AddedExclusionWork
{
  QString locator;
  QByteArray pathKey;
  QVector<ExcludedRelativeTarget> relativeTargets;
  QVector<qint64> membershipSubtreePrefixIds;
  QSet<qint64> membershipSubtreePrefixIdSet;
  QVector<MembershipGcKey> membershipExactTargets;
  qsizetype exactTargetIndex = 0;
  qsizetype subtreePrefixIndex = 0;
  QSet<qint64> exactParentPrefixIdsToPrune;
};

struct CachedLocatorPruneState
{
  QString locator;
  QString lexical;
  QByteArray exactKey;
  QByteArray descendantPrefix;
  QByteArray descendantUpper;
  bool initialized = false;
  bool exactFileDone = false;
  bool findingsDone = false;
  bool requeueDone = false;
  QVector<qint64> exactParentDirIds;
  qsizetype exactParentDirIndex = 0;
  QString exactLeafName;
  QVector<qint64> descendantDirIds;
  qsizetype descendantDirIndex = 0;
};

bool prepareCachedLocatorPruneState(
  const QString& locator, CachedLocatorPruneState* state, QString* errorMessage)
{
  const auto parsed = parseWindowsAbsoluteLocator(QStringView(locator));
  if (!parsed)
  {
    return fail(QStringLiteral("The cached locator path is invalid."), errorMessage);
  }
  const QByteArray exactKey = parsed->binaryKey();
  const QByteArray descendantPrefix = computeBinaryDescendantPrefix(*parsed);
  const std::optional<QByteArray> descendantUpper = computeBinaryRangeUpper(descendantPrefix);
  if (!descendantUpper)
  {
    return fail(QStringLiteral("The cached locator range could not be computed."), errorMessage);
  }
  state->locator = locator;
  state->lexical = parsed->lexical();
  state->exactKey = exactKey;
  state->descendantPrefix = descendantPrefix;
  state->descendantUpper = *descendantUpper;
  return true;
}

bool closeExcludedDirectoryIssuesInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QString& excludedLocator,
  const QByteArray& excludedPathKey,
  QSet<QString>* observedLeafSpellings,
  QString* errorMessage)
{
  const QString normalizedTarget = normalizePathForCompare(excludedLocator);
  std::optional<DirectoryPrefixRange> keyRange =
    excludedPathKey.isEmpty() ? std::nullopt : directoryKeyRangeForScopeKey(excludedPathKey);
  if (!keyRange && !excludedPathKey.isEmpty())
  {
    keyRange = DirectoryPrefixRange{
      excludedPathKey + QByteArray::fromHex("2F00"),
      excludedPathKey + QByteArray::fromHex("2F01")};
  }

  QSqlQuery scanIssues(database);
  if (!scanIssues.prepare(QStringLiteral(
        "SELECT id, directory_path_key, directory_locator "
        "FROM scan_directory_issues "
        "WHERE session_id = ? AND resolution = 0")))
  {
    return fail(scanIssues, errorMessage);
  }
  scanIssues.bindValue(0, sessionId);
  if (!scanIssues.exec())
  {
    return fail(scanIssues, errorMessage);
  }
  QVector<qint64> matchedIds;
  while (scanIssues.next())
  {
    const qint64 issueId = scanIssues.value(0).toLongLong();
    const QByteArray issuePathKey = scanIssues.value(1).toByteArray();
    const QString issueLocator = scanIssues.value(2).toString();
    const bool locatorMatch =
      !excludedLocator.isEmpty() && !issueLocator.isEmpty()
      && pathContains(excludedLocator, issueLocator);
    const bool keyMatch =
      !excludedPathKey.isEmpty()
      && (issuePathKey == excludedPathKey
          || (keyRange.has_value() && issuePathKey >= keyRange->prefix
              && issuePathKey < keyRange->upper));
    if (locatorMatch || keyMatch)
    {
      matchedIds.push_back(issueId);
      if (
        observedLeafSpellings != nullptr && !normalizedTarget.isEmpty()
        && normalizePathForCompare(issueLocator) == normalizedTarget)
      {
        if (const auto split = splitCanonicalFilePath(QStringView(issueLocator)))
        {
          observedLeafSpellings->insert(split->leafName);
        }
      }
    }
  }
  if (scanIssues.lastError().isValid())
  {
    return fail(scanIssues, errorMessage);
  }
  scanIssues.finish();

  const qint64 resolvedAt = nowMs();
  for (qsizetype offset = 0; offset < matchedIds.size(); offset += kSqlInChunkSize)
  {
    const qsizetype chunkSize = (std::min)(kSqlInChunkSize, matchedIds.size() - offset);
    QSqlQuery closeIssues(database);
    if (!closeIssues.prepare(
          QStringLiteral(
            "UPDATE scan_directory_issues SET resolution = 1, resolved_ms = ? "
            "WHERE session_id = ? AND resolution = 0 AND id IN (%1)")
            .arg(sqlPlaceholders(chunkSize))))
    {
      return fail(closeIssues, errorMessage);
    }
    closeIssues.bindValue(0, resolvedAt);
    closeIssues.bindValue(1, sessionId);
    for (qsizetype index = 0; index < chunkSize; ++index)
    {
      closeIssues.bindValue(static_cast<int>(2 + index), matchedIds.at(offset + index));
    }
    if (!closeIssues.exec())
    {
      return fail(closeIssues, errorMessage);
    }
  }
  return true;
}

bool collectMatchingParentFileDirectoryIdsInTransaction(
  QSqlDatabase& database,
  const SplitCanonicalFilePath& split,
  QVector<qint64>* dirIds,
  QString* errorMessage)
{
  QSet<qint64> seenDirIds;
  {
    QSqlQuery exactParent(database);
    if (!exactParent.prepare(QStringLiteral(
          "SELECT dir_id FROM file_directories WHERE dir_key = ?")))
    {
      return fail(exactParent, errorMessage);
    }
    exactParent.bindValue(0, split.dirKey);
    if (!exactParent.exec())
    {
      return fail(exactParent, errorMessage);
    }
    while (exactParent.next())
    {
      const qint64 dirId = exactParent.value(0).toLongLong();
      if (!seenDirIds.contains(dirId))
      {
        seenDirIds.insert(dirId);
        dirIds->push_back(dirId);
      }
    }
    if (exactParent.lastError().isValid())
    {
      return fail(exactParent, errorMessage);
    }
  }
#ifdef Q_OS_WIN
  {
    const QString targetParentCmp = normalizePathForCompare(split.dirPath);
    QSqlQuery parentQuery(database);
    if (!hasNonAsciiCharacters(split.dirPath))
    {
      if (!parentQuery.prepare(QStringLiteral(
            "SELECT dir_id, dir_path FROM file_directories "
            "WHERE replace(dir_path, '\\', '/') = ? COLLATE NOCASE")))
      {
        return fail(parentQuery, errorMessage);
      }
      parentQuery.bindValue(0, split.dirPath);
    }
    else
    {
      if (!parentQuery.prepare(QStringLiteral(
            "SELECT dir_id, dir_path FROM file_directories "
            "WHERE LOWER(replace(dir_path, '\\', '/')) GLOB ?")))
      {
        return fail(parentQuery, errorMessage);
      }
      parentQuery.bindValue(0, buildCaseInsensitiveExactGlobPattern(split.dirPath));
    }
    if (!parentQuery.exec())
    {
      return fail(parentQuery, errorMessage);
    }
    while (parentQuery.next())
    {
      const qint64 dirId = parentQuery.value(0).toLongLong();
      if (
        !seenDirIds.contains(dirId)
        && normalizePathForCompare(parentQuery.value(1).toString()) == targetParentCmp)
      {
        seenDirIds.insert(dirId);
        dirIds->push_back(dirId);
      }
    }
    if (parentQuery.lastError().isValid())
    {
      return fail(parentQuery, errorMessage);
    }
  }
#endif
  std::ranges::sort(*dirIds);
  return true;
}

bool collectObservedExclusionLeafSpellingsInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QString& excludedLocator,
  const QVector<ExcludedRelativeTarget>& relativeTargets,
  QSet<QString>* observedLeafSpellings,
  QString* errorMessage)
{
  if (observedLeafSpellings == nullptr)
  {
    return true;
  }
  for (const ExcludedRelativeTarget& target : relativeTargets)
  {
    QSqlQuery dirs(database);
#ifdef Q_OS_WIN
    if (hasNonAsciiCharacters(target.normalizedRelative))
    {
      if (!dirs.prepare(QStringLiteral(
            "SELECT relative_path FROM scan_discovery_dirs "
            "WHERE session_id = ? AND scope_ordinal = ? "
            "AND (replace(relative_path, '\\', '/') = ? COLLATE NOCASE "
            "OR LOWER(replace(relative_path, '\\', '/')) GLOB ?)")))
      {
        return fail(dirs, errorMessage);
      }
      dirs.bindValue(0, sessionId);
      dirs.bindValue(1, target.scopeOrdinal);
      dirs.bindValue(2, target.normalizedRelative);
      dirs.bindValue(3, buildCaseInsensitiveExactGlobPattern(target.normalizedRelative));
    }
    else
#endif
    {
      if (!dirs.prepare(QStringLiteral(
            "SELECT relative_path FROM scan_discovery_dirs "
            "WHERE session_id = ? AND scope_ordinal = ? "
            "AND replace(relative_path, '\\', '/') = ? COLLATE NOCASE")))
      {
        return fail(dirs, errorMessage);
      }
      dirs.bindValue(0, sessionId);
      dirs.bindValue(1, target.scopeOrdinal);
      dirs.bindValue(2, target.normalizedRelative);
    }
    if (!dirs.exec())
    {
      return fail(dirs, errorMessage);
    }
    while (dirs.next())
    {
      const QString rel =
        dirs.value(0).toString().replace(QLatin1Char('\\'), QLatin1Char('/'));
      const qsizetype slash = rel.lastIndexOf(QLatin1Char('/'));
      const QString leaf = slash >= 0 ? rel.sliced(slash + 1) : rel;
      if (!leaf.isEmpty())
      {
        observedLeafSpellings->insert(leaf);
      }
    }
    if (dirs.lastError().isValid())
    {
      return fail(dirs, errorMessage);
    }
  }

  const auto split = splitCanonicalFilePath(QStringView(excludedLocator));
  if (!split)
  {
    return true;
  }
  QVector<qint64> parentDirIds;
  if (!collectMatchingParentFileDirectoryIdsInTransaction(
        database, *split, &parentDirIds, errorMessage))
  {
    return false;
  }
  for (const qint64 parentDirId : std::as_const(parentDirIds))
  {
    QSqlQuery leafQuery(database);
#ifdef Q_OS_WIN
    if (!hasNonAsciiCharacters(split->leafName))
    {
      if (!leafQuery.prepare(QStringLiteral(
            "SELECT leaf_name FROM files "
            "WHERE dir_id = ? AND leaf_name = ? COLLATE NOCASE")))
      {
        return fail(leafQuery, errorMessage);
      }
      leafQuery.bindValue(0, parentDirId);
      leafQuery.bindValue(1, split->leafName);
    }
    else
    {
      if (!leafQuery.prepare(QStringLiteral(
            "SELECT leaf_name FROM files "
            "WHERE dir_id = ? AND LOWER(leaf_name) GLOB ?")))
      {
        return fail(leafQuery, errorMessage);
      }
      leafQuery.bindValue(0, parentDirId);
      leafQuery.bindValue(1, buildCaseInsensitiveExactGlobPattern(split->leafName));
    }
#else
    if (!leafQuery.prepare(QStringLiteral(
          "SELECT leaf_name FROM files WHERE dir_id = ? AND leaf_name = ?")))
    {
      return fail(leafQuery, errorMessage);
    }
    leafQuery.bindValue(0, parentDirId);
    leafQuery.bindValue(1, split->leafName);
#endif
    if (!leafQuery.exec())
    {
      return fail(leafQuery, errorMessage);
    }
    while (leafQuery.next())
    {
      const QString foundLeaf = leafQuery.value(0).toString();
      if (!foundLeaf.isEmpty())
      {
        observedLeafSpellings->insert(foundLeaf);
      }
    }
    if (leafQuery.lastError().isValid())
    {
      return fail(leafQuery, errorMessage);
    }
  }
  return true;
}

bool collectExcludedMembershipTargetsInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QString& excludedLocator,
  const QByteArray& excludedPathKey,
  const QSet<QString>& observedLeafSpellings,
  AddedExclusionWork* work,
  QString* errorMessage)
{
  const auto parsed = parseWindowsAbsoluteLocator(QStringView(excludedLocator));
  std::optional<CompactMembershipScopeRange> scopeRange =
    DurableScanState::compactMembershipScopeRange(excludedPathKey);
  if (!scopeRange.has_value() && parsed.has_value())
  {
    scopeRange = DurableScanState::compactMembershipScopeRange(parsed->binaryKey());
  }

  const auto addSubtreePrefix = [&](const qint64 prefixId) {
    if (prefixId > 0 && !work->membershipSubtreePrefixIdSet.contains(prefixId))
    {
      work->membershipSubtreePrefixIdSet.insert(prefixId);
      work->membershipSubtreePrefixIds.push_back(prefixId);
    }
  };

#ifdef Q_OS_WIN
  if (parsed.has_value())
  {
    const int kind = static_cast<int>(parsed->kind());
    const QString kindPrefix = QStringLiteral("WL1:%1:").arg(kind);
    const QString kindUpper = QStringLiteral("WL1:%1;").arg(kind);
    const QString targetDirKey = kindPrefix + parsed->lexical();
    QSqlQuery prefixes(database);
    if (!hasNonAsciiCharacters(parsed->lexical()))
    {
      if (parsed->lexical().endsWith(QLatin1Char('/')))
      {
        if (!prefixes.prepare(QStringLiteral(
              "SELECT id, dir_key FROM scan_discovery_membership_prefixes "
              "WHERE session_id = ? AND dir_key >= ? AND dir_key < ? "
              "AND dir_key LIKE ? ESCAPE '!' COLLATE NOCASE")))
        {
          return fail(prefixes, errorMessage);
        }
        prefixes.bindValue(0, sessionId);
        prefixes.bindValue(1, kindPrefix);
        prefixes.bindValue(2, kindUpper);
        prefixes.bindValue(3, escapeSqlLikeWithBang(targetDirKey) + QLatin1Char('%'));
      }
      else
      {
        if (!prefixes.prepare(QStringLiteral(
              "SELECT id, dir_key FROM scan_discovery_membership_prefixes "
              "WHERE session_id = ? AND dir_key >= ? AND dir_key < ? "
              "AND (dir_key = ? COLLATE NOCASE "
              "OR dir_key LIKE ? ESCAPE '!' COLLATE NOCASE)")))
        {
          return fail(prefixes, errorMessage);
        }
        prefixes.bindValue(0, sessionId);
        prefixes.bindValue(1, kindPrefix);
        prefixes.bindValue(2, kindUpper);
        prefixes.bindValue(3, targetDirKey);
        prefixes.bindValue(4, escapeSqlLikeWithBang(targetDirKey) + QStringLiteral("/%"));
      }
    }
    else
    {
      if (!prefixes.prepare(QStringLiteral(
            "SELECT id, dir_key FROM scan_discovery_membership_prefixes "
            "WHERE session_id = ? AND dir_key >= ? AND dir_key < ?")))
      {
        return fail(prefixes, errorMessage);
      }
      prefixes.bindValue(0, sessionId);
      prefixes.bindValue(1, kindPrefix);
      prefixes.bindValue(2, kindUpper);
    }
    if (!prefixes.exec())
    {
      return fail(prefixes, errorMessage);
    }
    while (prefixes.next())
    {
      const qint64 prefixId = prefixes.value(0).toLongLong();
      const QString dirKey = prefixes.value(1).toString();
      if (
        dirKey.startsWith(kindPrefix)
        && pathContains(parsed->lexical(), dirKey.sliced(kindPrefix.size())))
      {
        addSubtreePrefix(prefixId);
      }
    }
    if (prefixes.lastError().isValid())
    {
      return fail(prefixes, errorMessage);
    }
  }
  else
#endif
  if (scopeRange.has_value())
  {
    QSqlQuery prefixes(database);
    if (!prefixes.prepare(QStringLiteral(
          "SELECT id FROM scan_discovery_membership_prefixes "
          "WHERE session_id = ? AND (dir_key = ? OR (dir_key >= ? AND dir_key < ?))")))
    {
      return fail(prefixes, errorMessage);
    }
    prefixes.bindValue(0, sessionId);
    prefixes.bindValue(1, nonNullMembershipText(scopeRange->exactDirKey));
    prefixes.bindValue(2, nonNullMembershipText(scopeRange->subRangeStart));
    prefixes.bindValue(3, nonNullMembershipText(scopeRange->subRangeEnd));
    if (!prefixes.exec())
    {
      return fail(prefixes, errorMessage);
    }
    while (prefixes.next())
    {
      addSubtreePrefix(prefixes.value(0).toLongLong());
    }
    if (prefixes.lastError().isValid())
    {
      return fail(prefixes, errorMessage);
    }
  }

  std::ranges::sort(work->membershipSubtreePrefixIds);

  const auto addExactTarget = [&](const qint64 prefixId, const QByteArray& leafHash) {
    if (
      prefixId <= 0 || leafHash.size() != 16
      || work->membershipSubtreePrefixIdSet.contains(prefixId))
    {
      return;
    }
    const bool exists = std::ranges::any_of(
      work->membershipExactTargets, [&](const MembershipGcKey& entry) {
        return entry.prefixId == prefixId && entry.leafHash == leafHash;
      });
    if (!exists)
    {
      work->membershipExactTargets.push_back(MembershipGcKey{prefixId, leafHash});
    }
  };

  MembershipPrefixCache prefixCache;
  prefixCache.resetForSession(sessionId);
  if (!excludedPathKey.isEmpty())
  {
    const CompactMembershipKeyParts exactFromKey =
      DurableScanState::compactMembershipKeyParts(excludedPathKey);
    const std::optional<qint64> exactPrefixId = lookupMembershipPrefixId(
      database, sessionId, exactFromKey.dirKey, prefixCache, errorMessage);
    if (!exactPrefixId.has_value())
    {
      return false;
    }
    addExactTarget(*exactPrefixId, exactFromKey.leafHash);
  }

  if (parsed.has_value())
  {
    if (const auto split = splitCanonicalFilePath(QStringView(parsed->lexical())))
    {
      const CompactMembershipKeyParts parsedExact =
        DurableScanState::compactMembershipKeyParts(parsed->binaryKey());
      QVector<QByteArray> leafHashes;
      const auto addLeafHash = [&](const QByteArray& hash) {
        if (hash.size() == 16 && !leafHashes.contains(hash))
        {
          leafHashes.push_back(hash);
        }
      };
      const auto addLeafSpelling = [&](const QString& leaf) {
        if (leaf.isEmpty())
        {
          return;
        }
        addLeafHash(
          QCryptographicHash::hash(
            QByteArrayLiteral("LEAF:") + leaf.toUtf8(), QCryptographicHash::Sha256)
            .left(16));
      };
      addLeafHash(parsedExact.leafHash);
      addLeafSpelling(split->leafName);
      for (const QString& observed : observedLeafSpellings)
      {
        addLeafSpelling(observed);
      }
#ifdef Q_OS_WIN
      addLeafSpelling(split->leafName.toLower());
      addLeafSpelling(split->leafName.toUpper());
#endif

      QVector<qint64> parentPrefixIds;
#ifdef Q_OS_WIN
      const int kind = static_cast<int>(parsed->kind());
      const QString kindPrefix = QStringLiteral("WL1:%1:").arg(kind);
      const QString kindUpper = QStringLiteral("WL1:%1;").arg(kind);
      const QString parentDirLexical = parsedExact.dirKey.startsWith(kindPrefix)
                                         ? parsedExact.dirKey.sliced(kindPrefix.size())
                                         : QString{};
      if (!parentDirLexical.isEmpty())
      {
        const QString parentDirCmp = normalizePathForCompare(parentDirLexical);
        QSqlQuery parentQuery(database);
        if (!hasNonAsciiCharacters(parentDirLexical))
        {
          if (!parentQuery.prepare(QStringLiteral(
                "SELECT id, dir_key FROM scan_discovery_membership_prefixes "
                "WHERE session_id = ? AND dir_key >= ? AND dir_key < ? "
                "AND dir_key = ? COLLATE NOCASE")))
          {
            return fail(parentQuery, errorMessage);
          }
          parentQuery.bindValue(0, sessionId);
          parentQuery.bindValue(1, kindPrefix);
          parentQuery.bindValue(2, kindUpper);
          parentQuery.bindValue(3, parsedExact.dirKey);
        }
        else
        {
          if (!parentQuery.prepare(QStringLiteral(
                "SELECT id, dir_key FROM scan_discovery_membership_prefixes "
                "WHERE session_id = ? AND dir_key >= ? AND dir_key < ?")))
          {
            return fail(parentQuery, errorMessage);
          }
          parentQuery.bindValue(0, sessionId);
          parentQuery.bindValue(1, kindPrefix);
          parentQuery.bindValue(2, kindUpper);
        }
        if (!parentQuery.exec())
        {
          return fail(parentQuery, errorMessage);
        }
        while (parentQuery.next())
        {
          const qint64 prefixId = parentQuery.value(0).toLongLong();
          const QString dirKey = parentQuery.value(1).toString();
          if (
            dirKey.startsWith(kindPrefix)
            && normalizePathForCompare(dirKey.sliced(kindPrefix.size())) == parentDirCmp
            && !parentPrefixIds.contains(prefixId))
          {
            parentPrefixIds.push_back(prefixId);
          }
        }
        if (parentQuery.lastError().isValid())
        {
          return fail(parentQuery, errorMessage);
        }
      }
#else
      const std::optional<qint64> exactParentId = lookupMembershipPrefixId(
        database, sessionId, parsedExact.dirKey, prefixCache, errorMessage);
      if (!exactParentId.has_value())
      {
        return false;
      }
      if (*exactParentId > 0)
      {
        parentPrefixIds.push_back(*exactParentId);
      }
#endif
      for (const qint64 parentPrefixId : std::as_const(parentPrefixIds))
      {
        for (const QByteArray& leafHash : std::as_const(leafHashes))
        {
          addExactTarget(parentPrefixId, leafHash);
        }
      }
    }
  }
  return true;
}

bool pruneCachedLocatorCaseBlindPageInTransaction(
  QSqlDatabase& database,
  CachedLocatorPruneState& state,
  int& remaining,
  bool* moreRemaining,
  QString* errorMessage)
{
  if (!state.initialized)
  {
    if (const auto split = splitCanonicalFilePath(QStringView(state.lexical)))
    {
      state.exactLeafName = split->leafName;
      if (!collectMatchingParentFileDirectoryIdsInTransaction(
            database, *split, &state.exactParentDirIds, errorMessage))
      {
        return false;
      }
    }
    if (state.exactParentDirIds.isEmpty())
    {
      state.exactFileDone = true;
    }

    QSet<qint64> seenDescIds;
    {
      QSqlQuery descDirs(database);
#ifdef Q_OS_WIN
      const ScopeLikeFilter dirFilter =
        buildScopeLikeFilter(QStringList{state.lexical}, u"dir_path");
      if (!dirFilter.clause.isEmpty())
      {
        if (!descDirs.prepare(
              QStringLiteral(
                "SELECT dir_id, dir_path, (dir_key >= ? AND dir_key < ?) "
                "FROM file_directories "
                "WHERE (dir_key >= ? AND dir_key < ?) OR %1")
                .arg(dirFilter.clause)))
        {
          return fail(descDirs, errorMessage);
        }
        int bindIndex = 0;
        descDirs.bindValue(bindIndex++, state.descendantPrefix);
        descDirs.bindValue(bindIndex++, state.descendantUpper);
        descDirs.bindValue(bindIndex++, state.descendantPrefix);
        descDirs.bindValue(bindIndex++, state.descendantUpper);
        for (const QString& value : dirFilter.values)
        {
          descDirs.bindValue(bindIndex++, value);
        }
      }
      else
      {
        if (!descDirs.prepare(QStringLiteral(
              "SELECT dir_id, dir_path, 1 FROM file_directories "
              "WHERE dir_key >= ? AND dir_key < ?")))
        {
          return fail(descDirs, errorMessage);
        }
        descDirs.bindValue(0, state.descendantPrefix);
        descDirs.bindValue(1, state.descendantUpper);
      }
#else
      if (!descDirs.prepare(QStringLiteral(
            "SELECT dir_id, dir_path, 1 FROM file_directories "
            "WHERE dir_key >= ? AND dir_key < ?")))
      {
        return fail(descDirs, errorMessage);
      }
      descDirs.bindValue(0, state.descendantPrefix);
      descDirs.bindValue(1, state.descendantUpper);
#endif
      if (!descDirs.exec())
      {
        return fail(descDirs, errorMessage);
      }
      while (descDirs.next())
      {
        const qint64 dirId = descDirs.value(0).toLongLong();
        const QString dirPath = descDirs.value(1).toString();
        const bool binaryMatch = descDirs.value(2).toBool();
        if (
          !seenDescIds.contains(dirId)
          && (binaryMatch || pathContains(state.lexical, dirPath)))
        {
          seenDescIds.insert(dirId);
          state.descendantDirIds.push_back(dirId);
        }
      }
      if (descDirs.lastError().isValid())
      {
        return fail(descDirs, errorMessage);
      }
    }
    std::ranges::sort(state.descendantDirIds);
    state.initialized = true;
  }

  const auto deleteFileIds = [&](const QVector<qint64>& fileIds) {
    for (qsizetype offset = 0; offset < fileIds.size(); offset += kSqlInChunkSize)
    {
      const qsizetype chunkSize = (std::min)(kSqlInChunkSize, fileIds.size() - offset);
      QSqlQuery del(database);
      if (!del.prepare(
            QStringLiteral("DELETE FROM files WHERE file_id IN (%1)")
              .arg(sqlPlaceholders(chunkSize))))
      {
        return fail(del, errorMessage);
      }
      for (qsizetype index = 0; index < chunkSize; ++index)
      {
        del.bindValue(static_cast<int>(index), fileIds.at(offset + index));
      }
      if (!del.exec())
      {
        return fail(del, errorMessage);
      }
    }
    return true;
  };

  if (!state.exactFileDone)
  {
    while (state.exactParentDirIndex < state.exactParentDirIds.size() && remaining > 0)
    {
      const qint64 dirId = state.exactParentDirIds.at(state.exactParentDirIndex);
      const int batchLimit = remaining;
      QSqlQuery findFiles(database);
#ifdef Q_OS_WIN
      if (!hasNonAsciiCharacters(state.exactLeafName))
      {
        if (!findFiles.prepare(QStringLiteral(
              "SELECT file_id FROM files "
              "WHERE dir_id = ? AND leaf_name = ? COLLATE NOCASE "
              "ORDER BY file_id ASC LIMIT ?")))
        {
          return fail(findFiles, errorMessage);
        }
        findFiles.bindValue(0, dirId);
        findFiles.bindValue(1, state.exactLeafName);
        findFiles.bindValue(2, batchLimit);
      }
      else
      {
        if (!findFiles.prepare(QStringLiteral(
              "SELECT file_id FROM files "
              "WHERE dir_id = ? AND (leaf_name = ? OR LOWER(leaf_name) GLOB ?) "
              "ORDER BY file_id ASC LIMIT ?")))
        {
          return fail(findFiles, errorMessage);
        }
        findFiles.bindValue(0, dirId);
        findFiles.bindValue(1, state.exactLeafName);
        findFiles.bindValue(2, buildCaseInsensitiveExactGlobPattern(state.exactLeafName));
        findFiles.bindValue(3, batchLimit);
      }
#else
      if (!findFiles.prepare(QStringLiteral(
            "SELECT file_id FROM files "
            "WHERE dir_id = ? AND leaf_name = ? ORDER BY file_id ASC LIMIT ?")))
      {
        return fail(findFiles, errorMessage);
      }
      findFiles.bindValue(0, dirId);
      findFiles.bindValue(1, state.exactLeafName);
      findFiles.bindValue(2, batchLimit);
#endif
      if (!findFiles.exec())
      {
        return fail(findFiles, errorMessage);
      }
      QVector<qint64> fileIds;
      while (findFiles.next())
      {
        fileIds.push_back(findFiles.value(0).toLongLong());
      }
      if (findFiles.lastError().isValid())
      {
        return fail(findFiles, errorMessage);
      }
      findFiles.finish();
      if (!fileIds.isEmpty() && !deleteFileIds(fileIds))
      {
        return false;
      }
      remaining -= static_cast<int>(fileIds.size());
      if (static_cast<int>(fileIds.size()) < batchLimit)
      {
        ++state.exactParentDirIndex;
      }
      else
      {
        *moreRemaining = true;
        return true;
      }
    }
    if (state.exactParentDirIndex >= state.exactParentDirIds.size())
    {
      state.exactFileDone = true;
    }
    else
    {
      *moreRemaining = true;
      return true;
    }
  }

  while (state.descendantDirIndex < state.descendantDirIds.size() && remaining > 0)
  {
    const qint64 dirId = state.descendantDirIds.at(state.descendantDirIndex);
    const int batchLimit = remaining;
    QSqlQuery findFiles(database);
    if (!findFiles.prepare(QStringLiteral(
          "SELECT file_id FROM files WHERE dir_id = ? ORDER BY file_id ASC LIMIT ?")))
    {
      return fail(findFiles, errorMessage);
    }
    findFiles.bindValue(0, dirId);
    findFiles.bindValue(1, batchLimit);
    if (!findFiles.exec())
    {
      return fail(findFiles, errorMessage);
    }
    QVector<qint64> fileIds;
    while (findFiles.next())
    {
      fileIds.push_back(findFiles.value(0).toLongLong());
    }
    if (findFiles.lastError().isValid())
    {
      return fail(findFiles, errorMessage);
    }
    findFiles.finish();
    if (!fileIds.isEmpty() && !deleteFileIds(fileIds))
    {
      return false;
    }
    remaining -= static_cast<int>(fileIds.size());
    if (static_cast<int>(fileIds.size()) < batchLimit)
    {
      ++state.descendantDirIndex;
    }
    else
    {
      *moreRemaining = true;
      return true;
    }
  }
  if (state.descendantDirIndex < state.descendantDirIds.size())
  {
    *moreRemaining = true;
    return true;
  }

  const auto pruneValidationTable = [&](const QString& tableName, bool& doneFlag) {
    if (doneFlag)
    {
      return true;
    }
    if (remaining <= 0)
    {
      *moreRemaining = true;
      return true;
    }
    const int batchLimit = remaining;
    QSqlQuery findKeys(database);
#ifdef Q_OS_WIN
    const ScopeLikeFilter descFilter =
      buildScopeLikeFilter(QStringList{state.lexical}, u"path");
    const bool asciiOnly = !hasNonAsciiCharacters(state.lexical);
    QString sql = QStringLiteral(
      "SELECT path_key FROM %1 WHERE path_key = ? OR (path_key >= ? AND path_key < ?) OR %2")
                    .arg(
                      tableName,
                      asciiOnly
                        ? QStringLiteral("replace(path, '\\', '/') = ? COLLATE NOCASE")
                        : QStringLiteral("LOWER(replace(path, '\\', '/')) GLOB ?"));
    if (!descFilter.clause.isEmpty())
    {
      sql += QStringLiteral(" OR ") + descFilter.clause;
    }
    sql += QStringLiteral(" LIMIT ?");
    if (!findKeys.prepare(sql))
    {
      return fail(findKeys, errorMessage);
    }
    int bindIndex = 0;
    findKeys.bindValue(bindIndex++, state.exactKey);
    findKeys.bindValue(bindIndex++, state.descendantPrefix);
    findKeys.bindValue(bindIndex++, state.descendantUpper);
    findKeys.bindValue(
      bindIndex++,
      asciiOnly ? state.lexical : buildCaseInsensitiveExactGlobPattern(state.lexical));
    for (const QString& value : descFilter.values)
    {
      findKeys.bindValue(bindIndex++, value);
    }
    findKeys.bindValue(bindIndex, batchLimit);
#else
    if (!findKeys.prepare(
          QStringLiteral(
            "SELECT path_key FROM %1 "
            "WHERE path_key = ? OR (path_key >= ? AND path_key < ?) LIMIT ?")
            .arg(tableName)))
    {
      return fail(findKeys, errorMessage);
    }
    findKeys.bindValue(0, state.exactKey);
    findKeys.bindValue(1, state.descendantPrefix);
    findKeys.bindValue(2, state.descendantUpper);
    findKeys.bindValue(3, batchLimit);
#endif
    if (!findKeys.exec())
    {
      return fail(findKeys, errorMessage);
    }
    QVector<QByteArray> keys;
    while (findKeys.next())
    {
      keys.push_back(findKeys.value(0).toByteArray());
    }
    if (findKeys.lastError().isValid())
    {
      return fail(findKeys, errorMessage);
    }
    findKeys.finish();

    for (qsizetype offset = 0; offset < keys.size(); offset += kSqlInChunkSize)
    {
      const qsizetype chunkSize = (std::min)(kSqlInChunkSize, keys.size() - offset);
      QSqlQuery del(database);
      if (!del.prepare(
            QStringLiteral("DELETE FROM %1 WHERE path_key IN (%2)")
              .arg(tableName, sqlPlaceholders(chunkSize))))
      {
        return fail(del, errorMessage);
      }
      for (qsizetype index = 0; index < chunkSize; ++index)
      {
        del.bindValue(static_cast<int>(index), keys.at(offset + index));
      }
      if (!del.exec())
      {
        return fail(del, errorMessage);
      }
    }
    remaining -= static_cast<int>(keys.size());
    if (static_cast<int>(keys.size()) < batchLimit)
    {
      doneFlag = true;
    }
    else
    {
      *moreRemaining = true;
    }
    return true;
  };

  if (!pruneValidationTable(QStringLiteral("cache_validation_findings"), state.findingsDone))
  {
    return false;
  }
  if (*moreRemaining)
  {
    return true;
  }
  return pruneValidationTable(QStringLiteral("cache_validation_requeue"), state.requeueDone);
}

bool retireExcludedWorkPageInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int planGeneration,
  const bool checkMembershipCoverage,
  const int pageRowLimit,
  QVector<AddedExclusionWork>& addedExclusions,
  QVector<CachedLocatorPruneState>& cachePrunes,
  qint64& totalDebitedCandidates,
  qint64& totalDebitedChecked,
  bool& planFailedClosed,
  bool* moreRemaining,
  QString* errorMessage)
{
  *moreRemaining = false;
  int remaining = pageRowLimit;
  MembershipPrefixCache prefixCache;
  prefixCache.resetForSession(sessionId);

  const auto membershipCoveredByDebit = [&](const qint64 prefixId, const QByteArray& leafHash) {
    for (const AddedExclusionWork& work : std::as_const(addedExclusions))
    {
      if (work.membershipSubtreePrefixIdSet.contains(prefixId))
      {
        return true;
      }
      if (std::ranges::any_of(work.membershipExactTargets, [&](const MembershipGcKey& entry) {
            return entry.prefixId == prefixId && entry.leafHash == leafHash;
          }))
      {
        return true;
      }
    }
    return false;
  };

  const auto verifyFileRowTracked = [&](const QByteArray& filePathKey) -> bool {
    if (!checkMembershipCoverage || planFailedClosed)
    {
      return true;
    }
    if (filePathKey.isEmpty())
    {
      planFailedClosed = true;
      return true;
    }
    const CompactMembershipKeyParts parts =
      DurableScanState::compactMembershipKeyParts(filePathKey);
    const std::optional<qint64> prefixId =
      lookupMembershipPrefixId(database, sessionId, parts.dirKey, prefixCache, errorMessage);
    if (!prefixId.has_value())
    {
      return false;
    }
    if (*prefixId <= 0 || !membershipCoveredByDebit(*prefixId, parts.leafHash))
    {
      planFailedClosed = true;
      return true;
    }
    QSqlQuery probe(database);
    if (!probe.prepare(QStringLiteral(
          "SELECT 1 FROM scan_discovery_candidate_membership "
          "WHERE session_id = ? AND prefix_id = ? AND leaf_hash = ? AND plan_generation = ? "
          "LIMIT 1")))
    {
      return fail(probe, errorMessage);
    }
    probe.bindValue(0, sessionId);
    probe.bindValue(1, *prefixId);
    probe.bindValue(2, parts.leafHash);
    probe.bindValue(3, planGeneration);
    if (!probe.exec())
    {
      return fail(probe, errorMessage);
    }
    if (!probe.next())
    {
      planFailedClosed = true;
    }
    return true;
  };

  // Step A: Retire excluded discovery-file and spool rows before deleting
  // directories or debiting membership, so compact rows can materialize their
  // path against their parent directory and every retired file is proven
  // covered by a current-generation membership entry (or fails closed).
  for (const AddedExclusionWork& work : std::as_const(addedExclusions))
  {
    for (const ExcludedRelativeTarget& target : std::as_const(work.relativeTargets))
    {
      if (remaining <= 0)
      {
        *moreRemaining = true;
        return true;
      }
      {
        const int batchLimit = remaining;
        QSqlQuery findFiles(database);
#ifdef Q_OS_WIN
        const bool nonAsciiTarget = hasNonAsciiCharacters(target.normalizedRelative);
        const QString relativePredicate = nonAsciiTarget
          ? QStringLiteral(
              "(replace(d.relative_path, '\\', '/') = ? COLLATE NOCASE "
              "OR replace(d.relative_path, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE "
              "OR LOWER(replace(d.relative_path, '\\', '/')) GLOB ? "
              "OR LOWER(replace(d.relative_path, '\\', '/')) GLOB ?)")
          : QStringLiteral(
              "(replace(d.relative_path, '\\', '/') = ? COLLATE NOCASE "
              "OR replace(d.relative_path, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE)");
#else
        const QString relativePredicate = QStringLiteral(
          "(replace(d.relative_path, '\\', '/') = ? COLLATE NOCASE "
          "OR replace(d.relative_path, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE)");
#endif
        if (!findFiles.prepare(
              QStringLiteral(
                "SELECT f.id, f.path_key, f.leaf_name, f.leaf_key, d.relative_path "
                "FROM scan_discovery_files AS f "
                "JOIN scan_discovery_dirs AS d ON d.id = f.directory_id "
                "WHERE d.session_id = ? AND f.session_id = ? AND d.scope_ordinal = ? "
                "AND %1 ORDER BY f.id ASC LIMIT ?")
                .arg(relativePredicate)))
        {
          return fail(findFiles, errorMessage);
        }
        int bindIndex = 0;
        findFiles.bindValue(bindIndex++, sessionId);
        findFiles.bindValue(bindIndex++, sessionId);
        findFiles.bindValue(bindIndex++, target.scopeOrdinal);
        findFiles.bindValue(bindIndex++, target.normalizedRelative);
        findFiles.bindValue(bindIndex++, target.escapedLikePrefix);
#ifdef Q_OS_WIN
        if (nonAsciiTarget)
        {
          const QString exactGlob =
            buildCaseInsensitiveExactGlobPattern(target.normalizedRelative);
          findFiles.bindValue(bindIndex++, exactGlob);
          findFiles.bindValue(bindIndex++, exactGlob + QStringLiteral("/*"));
        }
#endif
        findFiles.bindValue(bindIndex, batchLimit);
        if (!findFiles.exec())
        {
          return fail(findFiles, errorMessage);
        }
        QVector<qint64> fileIds;
        QVector<QByteArray> fileKeysToVerify;
        while (findFiles.next())
        {
          fileIds.push_back(findFiles.value(0).toLongLong());
          if (checkMembershipCoverage && !planFailedClosed)
          {
            QByteArray filePathKey = findFiles.value(1).toByteArray();
            if (filePathKey.isEmpty())
            {
              const QString leafName = findFiles.value(2).toString();
              const QByteArray leafKey = findFiles.value(3).toByteArray();
              const QString dirRelative = findFiles.value(4).toString();
              if (!materializeCompactDiscoveryPath(
                    dirRelative, target.scopeLocator, leafName, leafKey, nullptr, &filePathKey))
              {
                filePathKey.clear();
              }
            }
            fileKeysToVerify.push_back(std::move(filePathKey));
          }
        }
        if (findFiles.lastError().isValid())
        {
          return fail(findFiles, errorMessage);
        }
        findFiles.finish();

        for (const QByteArray& filePathKey : std::as_const(fileKeysToVerify))
        {
          if (!verifyFileRowTracked(filePathKey))
          {
            return false;
          }
          if (planFailedClosed)
          {
            break;
          }
        }
        for (qsizetype offset = 0; offset < fileIds.size(); offset += kSqlInChunkSize)
        {
          const qsizetype chunkSize = (std::min)(kSqlInChunkSize, fileIds.size() - offset);
          QSqlQuery del(database);
          if (!del.prepare(
                QStringLiteral(
                  "DELETE FROM scan_discovery_files WHERE session_id = ? AND id IN (%1)")
                  .arg(sqlPlaceholders(chunkSize))))
          {
            return fail(del, errorMessage);
          }
          del.bindValue(0, sessionId);
          for (qsizetype index = 0; index < chunkSize; ++index)
          {
            del.bindValue(static_cast<int>(1 + index), fileIds.at(offset + index));
          }
          if (!del.exec())
          {
            return fail(del, errorMessage);
          }
        }
        remaining -= static_cast<int>(fileIds.size());
        if (static_cast<int>(fileIds.size()) == batchLimit)
        {
          *moreRemaining = true;
          return true;
        }
      }

      if (remaining <= 0)
      {
        *moreRemaining = true;
        return true;
      }
      {
        const int batchLimit = remaining;
        QSqlQuery findSpool(database);
#ifdef Q_OS_WIN
        const bool nonAsciiTarget = hasNonAsciiCharacters(target.normalizedRelative);
        const QString relativePredicate = nonAsciiTarget
          ? QStringLiteral(
              "(replace(d.relative_path, '\\', '/') = ? COLLATE NOCASE "
              "OR replace(d.relative_path, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE "
              "OR LOWER(replace(d.relative_path, '\\', '/')) GLOB ? "
              "OR LOWER(replace(d.relative_path, '\\', '/')) GLOB ?)")
          : QStringLiteral(
              "(replace(d.relative_path, '\\', '/') = ? COLLATE NOCASE "
              "OR replace(d.relative_path, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE)");
#else
        const QString relativePredicate = QStringLiteral(
          "(replace(d.relative_path, '\\', '/') = ? COLLATE NOCASE "
          "OR replace(d.relative_path, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE)");
#endif
        if (!findSpool.prepare(
              QStringLiteral(
                "SELECT s.directory_id, s.entry_kind, s.entry_key, s.leaf_name, d.relative_path "
                "FROM scan_discovery_file_spool AS s "
                "JOIN scan_discovery_dirs AS d "
                "ON d.session_id = s.session_id AND d.id = s.directory_id "
                "WHERE d.session_id = ? AND d.scope_ordinal = ? AND %1 LIMIT ?")
                .arg(relativePredicate)))
        {
          return fail(findSpool, errorMessage);
        }
        int bindIndex = 0;
        findSpool.bindValue(bindIndex++, sessionId);
        findSpool.bindValue(bindIndex++, target.scopeOrdinal);
        findSpool.bindValue(bindIndex++, target.normalizedRelative);
        findSpool.bindValue(bindIndex++, target.escapedLikePrefix);
#ifdef Q_OS_WIN
        if (nonAsciiTarget)
        {
          const QString exactGlob =
            buildCaseInsensitiveExactGlobPattern(target.normalizedRelative);
          findSpool.bindValue(bindIndex++, exactGlob);
          findSpool.bindValue(bindIndex++, exactGlob + QStringLiteral("/*"));
        }
#endif
        findSpool.bindValue(bindIndex, batchLimit);
        if (!findSpool.exec())
        {
          return fail(findSpool, errorMessage);
        }
        struct SpoolKey
        {
          qint64 directoryId = 0;
          int entryKind = 0;
          QByteArray entryKey;
        };
        QVector<SpoolKey> spoolKeys;
        QVector<QByteArray> spoolPathKeysToVerify;
        while (findSpool.next())
        {
          SpoolKey row{
            .directoryId = findSpool.value(0).toLongLong(),
            .entryKind = findSpool.value(1).toInt(),
            .entryKey = findSpool.value(2).toByteArray(),
          };
          if (checkMembershipCoverage && !planFailedClosed)
          {
            QByteArray filePathKey;
            if (row.entryKind == 1)
            {
              filePathKey = row.entryKey;
            }
            else
            {
              const QString leafName = findSpool.value(3).toString();
              const QString dirRelative = findSpool.value(4).toString();
              if (!materializeCompactDiscoveryPath(
                    dirRelative, target.scopeLocator, leafName, row.entryKey, nullptr,
                    &filePathKey))
              {
                filePathKey.clear();
              }
            }
            spoolPathKeysToVerify.push_back(std::move(filePathKey));
          }
          spoolKeys.push_back(std::move(row));
        }
        if (findSpool.lastError().isValid())
        {
          return fail(findSpool, errorMessage);
        }
        findSpool.finish();

        for (const QByteArray& filePathKey : std::as_const(spoolPathKeysToVerify))
        {
          if (!verifyFileRowTracked(filePathKey))
          {
            return false;
          }
          if (planFailedClosed)
          {
            break;
          }
        }
        if (!spoolKeys.isEmpty())
        {
          QSqlQuery del(database);
          if (!del.prepare(QStringLiteral(
                "DELETE FROM scan_discovery_file_spool "
                "WHERE session_id = ? AND directory_id = ? AND entry_kind = ? "
                "AND entry_key = ?")))
          {
            return fail(del, errorMessage);
          }
          for (const SpoolKey& row : std::as_const(spoolKeys))
          {
            del.bindValue(0, sessionId);
            del.bindValue(1, row.directoryId);
            del.bindValue(2, row.entryKind);
            del.bindValue(3, row.entryKey);
            if (!del.exec())
            {
              return fail(del, errorMessage);
            }
          }
        }
        remaining -= static_cast<int>(spoolKeys.size());
        if (static_cast<int>(spoolKeys.size()) == batchLimit)
        {
          *moreRemaining = true;
          return true;
        }
      }
    }
  }

  // Step B: Retire excluded frontier directories leaf-by-leaf in bounded pages,
  // queuing any non-excluded parent that was waiting only for the retired
  // folder before deleting its child.
  for (const AddedExclusionWork& work : std::as_const(addedExclusions))
  {
    for (const ExcludedRelativeTarget& target : std::as_const(work.relativeTargets))
    {
      while (remaining > 0)
      {
        const int batchLimit = remaining;
        QSqlQuery findLeaves(database);
        if (!findLeaves.prepare(QStringLiteral(
              "SELECT d.id, d.parent_directory_id, "
              "(CASE WHEN parent.id IS NOT NULL AND parent.state = 2 "
              "AND parent.pending_file_jobs = 0 "
              "AND NOT (replace(parent.relative_path, '\\', '/') = ? COLLATE NOCASE "
              "OR replace(parent.relative_path, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE) "
              "THEN 1 ELSE 0 END) "
              "FROM scan_discovery_dirs AS d "
              "LEFT JOIN scan_discovery_dirs AS parent "
              "ON parent.id = d.parent_directory_id AND parent.session_id = d.session_id "
              "WHERE d.session_id = ? AND d.scope_ordinal = ? "
              "AND (replace(d.relative_path, '\\', '/') = ? COLLATE NOCASE "
              "OR replace(d.relative_path, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE) "
              "AND NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
              "WHERE child.parent_directory_id = d.id) "
              "AND NOT EXISTS(SELECT 1 FROM scan_discovery_files AS file "
              "WHERE file.directory_id = d.id) "
              "AND NOT EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
              "WHERE spool.session_id = d.session_id AND spool.directory_id = d.id) "
              "ORDER BY d.id DESC LIMIT ?")))
        {
          return fail(findLeaves, errorMessage);
        }
        findLeaves.bindValue(0, target.normalizedRelative);
        findLeaves.bindValue(1, target.escapedLikePrefix);
        findLeaves.bindValue(2, sessionId);
        findLeaves.bindValue(3, target.scopeOrdinal);
        findLeaves.bindValue(4, target.normalizedRelative);
        findLeaves.bindValue(5, target.escapedLikePrefix);
        findLeaves.bindValue(6, batchLimit);
        if (!findLeaves.exec())
        {
          return fail(findLeaves, errorMessage);
        }
        QVector<qint64> dirIds;
        QSet<qint64> parentsToWake;
        while (findLeaves.next())
        {
          dirIds.push_back(findLeaves.value(0).toLongLong());
          if (!findLeaves.value(1).isNull() && findLeaves.value(2).toBool())
          {
            parentsToWake.insert(findLeaves.value(1).toLongLong());
          }
        }
        if (findLeaves.lastError().isValid())
        {
          return fail(findLeaves, errorMessage);
        }
        findLeaves.finish();

        if (dirIds.isEmpty())
        {
          break;
        }
        if (!parentsToWake.isEmpty())
        {
          const qint64 queuedAt = nowMs();
          QSqlQuery wake(database);
          if (!wake.prepare(QStringLiteral(
                "INSERT OR IGNORE INTO scan_directory_completion_queue("
                "session_id, directory_id, queued_ms) VALUES(?, ?, ?)")))
          {
            return fail(wake, errorMessage);
          }
          for (const qint64 parentId : std::as_const(parentsToWake))
          {
            wake.bindValue(0, sessionId);
            wake.bindValue(1, parentId);
            wake.bindValue(2, queuedAt);
            if (!wake.exec())
            {
              return fail(wake, errorMessage);
            }
          }
        }
        for (qsizetype offset = 0; offset < dirIds.size(); offset += kSqlInChunkSize)
        {
          const qsizetype chunkSize = (std::min)(kSqlInChunkSize, dirIds.size() - offset);
          QSqlQuery del(database);
          if (!del.prepare(
                QStringLiteral(
                  "DELETE FROM scan_discovery_dirs WHERE session_id = ? AND id IN (%1)")
                  .arg(sqlPlaceholders(chunkSize))))
          {
            return fail(del, errorMessage);
          }
          del.bindValue(0, sessionId);
          for (qsizetype index = 0; index < chunkSize; ++index)
          {
            del.bindValue(static_cast<int>(1 + index), dirIds.at(offset + index));
          }
          if (!del.exec())
          {
            return fail(del, errorMessage);
          }
        }
        remaining -= static_cast<int>(dirIds.size());
        if (remaining <= 0)
        {
          *moreRemaining = true;
          return true;
        }
      }
      if (remaining <= 0)
      {
        *moreRemaining = true;
        return true;
      }
    }
  }

  // Step C: Debit and delete excluded candidate-membership rows (case-blind
  // across all matching prefix spellings) and prune empty prefix rows so the
  // exact plan total stays accurate and interrupted recovery cannot resurrect
  // excluded members.
  const auto pruneEmptyPrefix = [&](const qint64 prefixId) {
    QSqlQuery prune(database);
    if (!prune.prepare(QStringLiteral(
          "DELETE FROM scan_discovery_membership_prefixes "
          "WHERE session_id = ? AND id = ? "
          "AND NOT EXISTS(SELECT 1 FROM scan_discovery_candidate_membership AS member "
          "WHERE member.session_id = scan_discovery_membership_prefixes.session_id "
          "AND member.prefix_id = scan_discovery_membership_prefixes.id)")))
    {
      return fail(prune, errorMessage);
    }
    prune.bindValue(0, sessionId);
    prune.bindValue(1, prefixId);
    return prune.exec() ? true : fail(prune, errorMessage);
  };

  for (AddedExclusionWork& work : addedExclusions)
  {
    while (work.exactTargetIndex < work.membershipExactTargets.size() && remaining > 0)
    {
      const MembershipGcKey& target = work.membershipExactTargets.at(work.exactTargetIndex);
      QSqlQuery readMember(database);
      if (!readMember.prepare(QStringLiteral(
            "SELECT plan_generation, checked_generation "
            "FROM scan_discovery_candidate_membership "
            "WHERE session_id = ? AND prefix_id = ? AND leaf_hash = ?")))
      {
        return fail(readMember, errorMessage);
      }
      readMember.bindValue(0, sessionId);
      readMember.bindValue(1, target.prefixId);
      readMember.bindValue(2, target.leafHash);
      if (!readMember.exec())
      {
        return fail(readMember, errorMessage);
      }
      if (readMember.next())
      {
        const int rowPlanGen = readMember.value(0).toInt();
        const int rowCheckedGen = readMember.value(1).toInt();
        readMember.finish();
        QSqlQuery delMember(database);
        if (!delMember.prepare(QStringLiteral(
              "DELETE FROM scan_discovery_candidate_membership "
              "WHERE session_id = ? AND prefix_id = ? AND leaf_hash = ?")))
        {
          return fail(delMember, errorMessage);
        }
        delMember.bindValue(0, sessionId);
        delMember.bindValue(1, target.prefixId);
        delMember.bindValue(2, target.leafHash);
        if (!delMember.exec())
        {
          return fail(delMember, errorMessage);
        }
        if (rowPlanGen == planGeneration)
        {
          ++totalDebitedCandidates;
          if (rowCheckedGen == planGeneration)
          {
            ++totalDebitedChecked;
          }
        }
        work.exactParentPrefixIdsToPrune.insert(target.prefixId);
        --remaining;
      }
      else if (readMember.lastError().isValid())
      {
        return fail(readMember, errorMessage);
      }
      ++work.exactTargetIndex;
    }
    if (work.exactTargetIndex < work.membershipExactTargets.size())
    {
      *moreRemaining = true;
      return true;
    }
    if (!work.exactParentPrefixIdsToPrune.isEmpty())
    {
      for (const qint64 prefixId : std::as_const(work.exactParentPrefixIdsToPrune))
      {
        if (!pruneEmptyPrefix(prefixId))
        {
          return false;
        }
      }
      work.exactParentPrefixIdsToPrune.clear();
    }

    while (work.subtreePrefixIndex < work.membershipSubtreePrefixIds.size() && remaining > 0)
    {
      const qint64 prefixId = work.membershipSubtreePrefixIds.at(work.subtreePrefixIndex);
      const int batchLimit = remaining;
      QSqlQuery readMembers(database);
      if (!readMembers.prepare(QStringLiteral(
            "SELECT leaf_hash, plan_generation, checked_generation "
            "FROM scan_discovery_candidate_membership "
            "WHERE session_id = ? AND prefix_id = ? "
            "ORDER BY leaf_hash ASC LIMIT ?")))
      {
        return fail(readMembers, errorMessage);
      }
      readMembers.bindValue(0, sessionId);
      readMembers.bindValue(1, prefixId);
      readMembers.bindValue(2, batchLimit);
      if (!readMembers.exec())
      {
        return fail(readMembers, errorMessage);
      }
      QVector<QByteArray> leafHashes;
      qint64 batchDebitedCandidates = 0;
      qint64 batchDebitedChecked = 0;
      while (readMembers.next())
      {
        leafHashes.push_back(readMembers.value(0).toByteArray());
        if (readMembers.value(1).toInt() == planGeneration)
        {
          ++batchDebitedCandidates;
          if (readMembers.value(2).toInt() == planGeneration)
          {
            ++batchDebitedChecked;
          }
        }
      }
      if (readMembers.lastError().isValid())
      {
        return fail(readMembers, errorMessage);
      }
      readMembers.finish();

      for (qsizetype offset = 0; offset < leafHashes.size(); offset += kSqlInChunkSize)
      {
        const qsizetype chunkSize = (std::min)(kSqlInChunkSize, leafHashes.size() - offset);
        QSqlQuery delMembers(database);
        if (!delMembers.prepare(
              QStringLiteral(
                "DELETE FROM scan_discovery_candidate_membership "
                "WHERE session_id = ? AND prefix_id = ? AND leaf_hash IN (%1)")
                .arg(sqlPlaceholders(chunkSize))))
        {
          return fail(delMembers, errorMessage);
        }
        delMembers.bindValue(0, sessionId);
        delMembers.bindValue(1, prefixId);
        for (qsizetype index = 0; index < chunkSize; ++index)
        {
          delMembers.bindValue(static_cast<int>(2 + index), leafHashes.at(offset + index));
        }
        if (!delMembers.exec())
        {
          return fail(delMembers, errorMessage);
        }
      }
      totalDebitedCandidates += batchDebitedCandidates;
      totalDebitedChecked += batchDebitedChecked;
      remaining -= static_cast<int>(leafHashes.size());
      if (static_cast<int>(leafHashes.size()) < batchLimit)
      {
        if (!pruneEmptyPrefix(prefixId))
        {
          return false;
        }
        ++work.subtreePrefixIndex;
      }
      else
      {
        *moreRemaining = true;
        return true;
      }
    }
    if (work.subtreePrefixIndex < work.membershipSubtreePrefixIds.size())
    {
      *moreRemaining = true;
      return true;
    }
  }

  // Step D: Prune cached index rows (files, cache_validation_findings,
  // cache_validation_requeue) case-blind in bounded pages.
  for (CachedLocatorPruneState& state : cachePrunes)
  {
    if (
      state.initialized && state.exactFileDone
      && state.descendantDirIndex >= state.descendantDirIds.size() && state.findingsDone
      && state.requeueDone)
    {
      continue;
    }
    if (remaining <= 0)
    {
      *moreRemaining = true;
      return true;
    }
    bool locatorMore = false;
    if (!pruneCachedLocatorCaseBlindPageInTransaction(
          database, state, remaining, &locatorMore, errorMessage))
    {
      return false;
    }
    if (locatorMore)
    {
      *moreRemaining = true;
      return true;
    }
  }

  return true;
}

bool databaseTableExists(
  const QSqlDatabase& database,
  const QString& tableName,
  bool* exists,
  QString* errorMessage)
{
  if (exists != nullptr)
  {
    *exists = false;
  }
  if (tableName.isEmpty())
  {
    return fail(QStringLiteral("The database table name is invalid."), errorMessage);
  }
  QSqlQuery probe(database);
  if (!probe.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM sqlite_master "
        "WHERE type='table' AND name=?)")))
  {
    return fail(probe, errorMessage);
  }
  probe.bindValue(0, tableName);
  if (!probe.exec() || !probe.next())
  {
    return fail(probe, errorMessage);
  }
  if (exists != nullptr)
  {
    *exists = probe.value(0).toBool();
  }
  return true;
}

bool sessionRetirementBlockers(
  QSqlDatabase& database,
  const qint64 sessionId,
  bool* activeLease,
  bool* unresolvedDirectoryIssue,
  QString* errorMessage,
  const QVector<QString>* activeIncludedScopeLocators = nullptr,
  const QVector<QString>* activeExcludedScopeLocators = nullptr,
  const int maximumIssueRows = 0,
  bool* issueInspectionIncomplete = nullptr,
  QString* issueScopeLocator = nullptr)
{
  if (issueInspectionIncomplete != nullptr)
    *issueInspectionIncomplete = false;
  if (issueScopeLocator != nullptr)
    issueScopeLocator->clear();
  if (activeLease != nullptr)
  {
    *activeLease = false;
  }
  if (unresolvedDirectoryIssue != nullptr)
  {
    *unresolvedDirectoryIssue = false;
  }
  QSqlQuery leaseQuery(database);
  if (!leaseQuery.prepare(QStringLiteral(
        "SELECT EXISTS("
        "SELECT 1 FROM scan_discovery_dirs WHERE session_id=? AND state=1 "
        "UNION ALL SELECT 1 FROM scan_discovery_files WHERE session_id=? AND state=1 "
        "UNION ALL SELECT 1 FROM scan_discovery_journal_candidates "
        "WHERE session_id=? AND state=1 "
        // A non-journal state=1 row is the durable fallback-pass marker, not
        // an ownership lease. Journal state=1 is different: it is the active
        // fence/cursor and must continue to block retirement.
        "UNION ALL SELECT 1 FROM scan_discovery_volumes "
        "WHERE session_id=? AND journal_supported=1 AND state=1)")))
  {
    return fail(leaseQuery, errorMessage);
  }
  leaseQuery.bindValue(0, sessionId);
  leaseQuery.bindValue(1, sessionId);
  leaseQuery.bindValue(2, sessionId);
  leaseQuery.bindValue(3, sessionId);
  if (!leaseQuery.exec() || !leaseQuery.next())
  {
    return fail(leaseQuery, errorMessage);
  }
  if (activeLease != nullptr)
  {
    *activeLease = leaseQuery.value(0).toBool();
  }
  leaseQuery.finish();
  if (unresolvedDirectoryIssue != nullptr)
  {
    // Superseded issue rows are historical evidence. They block retirement
    // only when their scope is still covered by the next scan's included
    // contract. Intrinsic policy paths are always safe skips.
    QSqlQuery issueQuery(database);
    QString issueSql = QStringLiteral(
          "SELECT scope_locator,directory_locator FROM scan_directory_issues "
          "WHERE session_id=? AND resolution=0");
    if (maximumIssueRows > 0)
      issueSql += QStringLiteral(" LIMIT %1").arg(maximumIssueRows + 1);
    if (!issueQuery.prepare(issueSql))
    {
      return fail(issueQuery, errorMessage);
    }
    issueQuery.bindValue(0, sessionId);
    if (!issueQuery.exec())
    {
      return fail(issueQuery, errorMessage);
    }
    int examinedIssues = 0;
    while (issueQuery.next())
    {
      if (maximumIssueRows > 0 && examinedIssues++ >= maximumIssueRows)
      {
        if (issueInspectionIncomplete != nullptr)
          *issueInspectionIncomplete = true;
        break;
      }
      const QString scopeLocator = issueQuery.value(0).toString();
      const QString directoryLocator = issueQuery.value(1).toString();
      if (isIntrinsicProtectedRootPath(directoryLocator.toStdWString()))
      {
        continue;
      }
      // An unresolved row below an enabled physical exclusion is intentionally
      // non-actionable for the next baseline.  Treat it like an intrinsic
      // policy skip for retirement purposes, but keep the row in the archive
      // so the user can still inspect its historical provenance.  This is
      // deliberately exact path containment; unrelated nested lookalikes do
      // not get hidden.
      if (
        activeExcludedScopeLocators != nullptr
        && std::ranges::any_of(
          *activeExcludedScopeLocators,
          [&](const QString& excludedLocator) {
            return pathContains(excludedLocator, directoryLocator);
          }))
      {
        continue;
      }
      if (activeIncludedScopeLocators != nullptr)
      {
        const QString normalizedIssueScope = normalizePathForCompare(scopeLocator);
        const QString normalizedIssueDirectory = normalizePathForCompare(directoryLocator);
        // A malformed historical locator cannot be safely associated with the
        // current contract. Keep the conservative blocker in that case.
        if (normalizedIssueScope.isEmpty() && normalizedIssueDirectory.isEmpty())
        {
          *unresolvedDirectoryIssue = true;
          break;
        }
        const bool affectsCurrentContract = std::ranges::any_of(
          *activeIncludedScopeLocators, [&](const QString& includedLocator) {
            const QString normalizedIncluded = normalizePathForCompare(includedLocator);
            return !normalizedIncluded.isEmpty()
                   && (normalizedIncluded == normalizedIssueScope
                       || normalizedIncluded == normalizedIssueDirectory
                       || pathContains(includedLocator, scopeLocator)
                       || pathContains(includedLocator, directoryLocator));
          });
        if (!affectsCurrentContract)
        {
          continue;
        }
      }
      *unresolvedDirectoryIssue = true;
      if (issueScopeLocator != nullptr)
        *issueScopeLocator = scopeLocator;
      break;
    }
    if (issueQuery.lastError().isValid())
    {
      return fail(issueQuery, errorMessage);
    }
  }
  return true;
}

bool loadScopeLocators(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int scopeKind,
  QVector<QString>* locators,
  QString* errorMessage,
  const int maximumLocators = 0)
{
  if (locators != nullptr)
  {
    locators->clear();
  }
  QSqlQuery query(database);
  QString sql = QStringLiteral(
        "SELECT locator FROM scan_discovery_scopes "
        "WHERE session_id=? AND scope_kind=? AND enabled=1 ORDER BY ordinal");
  if (maximumLocators > 0)
    sql += QStringLiteral(" LIMIT %1").arg(maximumLocators + 1);
  if (!query.prepare(sql))
  {
    return fail(query, errorMessage);
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, scopeKind);
  if (!query.exec())
  {
    return fail(query, errorMessage);
  }
  while (query.next())
  {
    const QString locator = query.value(0).toString();
    if (locator.isEmpty())
    {
      return fail(QStringLiteral("The current discovery scope has no locator."), errorMessage);
    }
    if (locators != nullptr)
    {
      if (maximumLocators > 0 && locators->size() >= maximumLocators)
        return fail(QStringLiteral("The scope contract exceeds the inspection limit."), errorMessage);
      locators->push_back(locator);
    }
  }
  if (query.lastError().isValid())
  {
    return fail(query, errorMessage);
  }
  return true;
}

bool sessionHasRetirableFrontier(
  QSqlDatabase& database, const qint64 sessionId, bool* present, QString* errorMessage)
{
  if (present != nullptr)
  {
    *present = false;
  }
  bool activeCountsTableExists = false;
  bool activeCountStateTableExists = false;
  bool spoolCountsTableExists = false;
  bool spoolCountStateTableExists = false;
  if (!databaseTableExists(
        database,
        QStringLiteral("scan_discovery_active_volume_counts"),
        &activeCountsTableExists,
        errorMessage)
      || !databaseTableExists(
           database,
           QStringLiteral("scan_discovery_active_volume_count_state"),
           &activeCountStateTableExists,
           errorMessage)
      || !databaseTableExists(
           database,
           QStringLiteral("scan_discovery_spool_volume_counts"),
           &spoolCountsTableExists,
           errorMessage)
      || !databaseTableExists(
           database,
           QStringLiteral("scan_discovery_spool_volume_count_state"),
           &spoolCountStateTableExists,
           errorMessage))
  {
    return false;
  }
  QString frontierSql = QStringLiteral(
    "SELECT EXISTS("
    "SELECT 1 FROM scan_discovery_candidate_membership WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_discovery_membership_prefixes WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_discovery_scopes WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_discovery_volumes WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_discovery_volume_deferrals WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_discovery_volume_admission WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_discovery_dirs WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_directory_completion_queue WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_discovery_files WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_discovery_file_spool WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_change_queue WHERE session_id=? "
    "UNION ALL SELECT 1 FROM scan_discovery_journal_candidates WHERE session_id=?");
  if (activeCountsTableExists)
  {
    frontierSql += QStringLiteral(
      " UNION ALL SELECT 1 FROM scan_discovery_active_volume_counts WHERE session_id=?");
  }
  if (activeCountStateTableExists)
  {
    frontierSql += QStringLiteral(
      " UNION ALL SELECT 1 FROM scan_discovery_active_volume_count_state WHERE session_id=?");
  }
  if (spoolCountsTableExists)
  {
    frontierSql += QStringLiteral(
      " UNION ALL SELECT 1 FROM scan_discovery_spool_volume_counts WHERE session_id=?");
  }
  if (spoolCountStateTableExists)
  {
    frontierSql += QStringLiteral(
      " UNION ALL SELECT 1 FROM scan_discovery_spool_volume_count_state WHERE session_id=?");
  }
  frontierSql += QLatin1Char(')');
  QSqlQuery query(database);
  if (!query.prepare(frontierSql))
  {
    return fail(query, errorMessage);
  }
  int bindIndex = 0;
  for (; bindIndex < 12; ++bindIndex)
  {
    query.bindValue(bindIndex, sessionId);
  }
  if (activeCountsTableExists)
  {
    query.bindValue(bindIndex++, sessionId);
  }
  if (activeCountStateTableExists)
  {
    query.bindValue(bindIndex++, sessionId);
  }
  if (spoolCountsTableExists)
  {
    query.bindValue(bindIndex++, sessionId);
  }
  if (spoolCountStateTableExists)
  {
    query.bindValue(bindIndex++, sessionId);
  }
  if (!query.exec() || !query.next())
  {
    return fail(query, errorMessage);
  }
  if (present != nullptr)
  {
    *present = query.value(0).toBool();
  }
  return true;
}

bool markSupersededSessionsInTransaction(
  QSqlDatabase& database,
  const qint64 currentSessionId,
  qint64* sessionsRetired,
  bool* blockedByLease,
  const int maximumSessions,
  QString* errorMessage,
  SupersededSessionGcContinuation* gcContinuation = nullptr)
{
  if (sessionsRetired != nullptr)
  {
    *sessionsRetired = 0;
  }
  if (blockedByLease != nullptr)
  {
    *blockedByLease = false;
  }
  if (currentSessionId <= 0 || maximumSessions <= 0)
  {
    return fail(QStringLiteral("The current discovery session is invalid."), errorMessage);
  }

  QSqlQuery candidates(database);
  const QString candidateSql = gcContinuation != nullptr
    ? QStringLiteral(
        "SELECT session.id,session.state,gc.session_id FROM scan_discovery_sessions AS session "
        "LEFT JOIN scan_discovery_gc_cursor AS gc ON gc.session_id=session.id "
        "WHERE session.id>? ORDER BY session.id LIMIT 65")
    : QStringLiteral(
        "SELECT id,state FROM scan_discovery_sessions "
        "WHERE id<>? AND state BETWEEN 0 AND 5 "
        "AND NOT EXISTS(SELECT 1 FROM scan_discovery_gc_cursor AS gc "
        "WHERE gc.session_id=scan_discovery_sessions.id) "
        "ORDER BY generation,id");
  if (!candidates.prepare(candidateSql))
  {
    return fail(candidates, errorMessage);
  }
  candidates.bindValue(0, gcContinuation != nullptr
                           ? gcContinuation->retirementAfterSessionId : currentSessionId);
  if (!candidates.exec())
  {
    return fail(candidates, errorMessage);
  }

  QSqlQuery retirePartial(database);
  if (!retirePartial.prepare(QStringLiteral(
        "UPDATE scan_discovery_sessions SET state=6, coverage_state=0, "
        "completed_ms=NULL, updated_ms=? "
        "WHERE id=? AND state BETWEEN 0 AND 4")))
  {
    return fail(retirePartial, errorMessage);
  }
  QSqlQuery retireCompleted(database);
  if (!retireCompleted.prepare(QStringLiteral(
        // Completed sessions retain their state/coverage/completion timestamp
        // as compact provenance.  The independent GC cursor makes this row
        // non-resumable without overwriting its diagnostic error text.
        "UPDATE scan_discovery_sessions SET updated_ms=? "
        "WHERE id=? AND state=5")))
  {
    return fail(retireCompleted, errorMessage);
  }
  QSqlQuery createCursor(database);
  if (!createCursor.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_gc_cursor("
        "session_id,phase,table_name,cursor_kind,last_numeric_key,last_blob_key,updated_ms) "
        "VALUES(?,0,'scan_directory_completion_queue',0,0,X'',?)")))
  {
    return fail(createCursor, errorMessage);
  }
  qint64 retired = 0;
  int examined = 0;
  if (gcContinuation != nullptr)
    gcContinuation->retirementComplete = true;
  while (candidates.next())
  {
    const qint64 sessionId = candidates.value(0).toLongLong();
    const int sessionState = candidates.value(1).toInt();
    if (retired >= maximumSessions || (gcContinuation != nullptr && examined >= 64))
    {
      if (gcContinuation != nullptr)
        gcContinuation->retirementComplete = false;
      break;
    }
    ++examined;
    if (gcContinuation != nullptr)
    {
      gcContinuation->retirementAfterSessionId = sessionId;
      if (sessionId == currentSessionId || sessionState < 0 || sessionState > 5
          || !candidates.value(2).isNull())
        continue;
    }
    if (sessionState == 5)
    {
      bool hasFrontier = false;
      if (!sessionHasRetirableFrontier(database, sessionId, &hasFrontier, errorMessage))
      {
        return false;
      }
      if (!hasFrontier)
      {
        continue;
      }
    }
    bool activeLease = false;
    if (!sessionRetirementBlockers(
          database,
          sessionId,
          &activeLease,
          nullptr,
          errorMessage))
    {
      return false;
    }
    if (activeLease)
    {
      if (blockedByLease != nullptr)
      {
        *blockedByLease = true;
      }
      continue;
    }
    // Archived issues retain their own evidence. Only live ownership, not
    // historical failures, requires this superseded work queue to survive.
    QSqlQuery& retire = sessionState == 5 ? retireCompleted : retirePartial;
    retire.bindValue(0, nowMs());
    retire.bindValue(1, sessionId);
    if (!retire.exec())
    {
      return fail(retire, errorMessage);
    }
    if (retire.numRowsAffected() == 1)
    {
      createCursor.bindValue(0, sessionId);
      createCursor.bindValue(1, nowMs());
      if (!createCursor.exec())
      {
        return fail(createCursor, errorMessage);
      }
      createCursor.finish();
      if (gcContinuation != nullptr)
        gcContinuation->afterSessionId = std::min(gcContinuation->afterSessionId, sessionId - 1);
      ++retired;
    }
    retire.finish();
  }
  if (candidates.lastError().isValid())
  {
    return fail(candidates, errorMessage);
  }
  if (sessionsRetired != nullptr)
  {
    *sessionsRetired = retired;
  }
  return true;
}

bool updateSupersededSessionGcCursor(
  QSqlDatabase& database,
  const qint64 sessionId,
  const SupersededSessionGcPhase phase,
  const qint64 numericCursor,
  const QByteArray& blobCursor,
  QString* errorMessage)
{
  QSqlQuery update(database);
  if (!update.prepare(QStringLiteral(
        "UPDATE scan_discovery_gc_cursor SET phase=?,table_name=?,cursor_kind=?,"
        "last_numeric_key=?,last_blob_key=?,updated_ms=? WHERE session_id=?")))
  {
    return fail(update, errorMessage);
  }
  const bool hasBlobCursor = !blobCursor.isEmpty();
  update.bindValue(0, static_cast<int>(phase));
  update.bindValue(1, supersededSessionGcTableName(phase));
  update.bindValue(2, hasBlobCursor ? 1 : 0);
  update.bindValue(3, std::max<qint64>(0, numericCursor));
  update.bindValue(4, hasBlobCursor ? blobCursor : QByteArray("", 0));
  update.bindValue(5, nowMs());
  update.bindValue(6, sessionId);
  if (!update.exec() || update.numRowsAffected() != 1)
  {
    return fail(
      update.lastError().text().isEmpty()
        ? QStringLiteral("The superseded-session garbage-collection cursor was lost.")
        : update.lastError().text(),
      errorMessage);
  }
  return true;
}

bool supersededSessionGcWorkRemains(
  QSqlDatabase& database,
  const qint64 currentSessionId,
  bool* remains,
  QString* errorMessage)
{
  if (remains != nullptr)
  {
    *remains = false;
  }
  QSqlQuery cursor(database);
  if (!cursor.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM scan_discovery_gc_cursor "
        "WHERE session_id<>? AND phase<10)")))
  {
    return fail(cursor, errorMessage);
  }
  cursor.bindValue(0, currentSessionId);
  if (!cursor.exec() || !cursor.next())
  {
    return fail(cursor, errorMessage);
  }
  if (cursor.value(0).toBool())
  {
    if (remains != nullptr)
    {
      *remains = true;
    }
    return true;
  }

  QSqlQuery candidates(database);
  if (!candidates.prepare(QStringLiteral(
        "SELECT id,state FROM scan_discovery_sessions "
        "WHERE id<>? AND state BETWEEN 0 AND 5 "
        "AND NOT EXISTS(SELECT 1 FROM scan_discovery_gc_cursor AS gc "
        "WHERE gc.session_id=scan_discovery_sessions.id) ORDER BY id")))
  {
    return fail(candidates, errorMessage);
  }
  candidates.bindValue(0, currentSessionId);
  if (!candidates.exec())
  {
    return fail(candidates, errorMessage);
  }
  while (candidates.next())
  {
    if (candidates.value(1).toInt() <= 4)
    {
      if (remains != nullptr)
      {
        *remains = true;
      }
      return true;
    }
    bool hasFrontier = false;
    if (!sessionHasRetirableFrontier(
          database, candidates.value(0).toLongLong(), &hasFrontier, errorMessage))
    {
      return false;
    }
    if (hasFrontier)
    {
      if (remains != nullptr)
      {
        *remains = true;
      }
      return true;
    }
  }
  if (candidates.lastError().isValid())
  {
    return fail(candidates, errorMessage);
  }
  return true;
}

struct GcCursorRepairPage
{
  qint64 afterSessionId = 0;
  qint64 firstRepairedSessionId = 0;
  int repaired = 0;
  bool moreRemaining = false;
};

std::optional<GcCursorRepairPage> repairLateGcCursorPage(
  QSqlDatabase& database,
  const qint64 currentSessionId,
  const qint64 afterSessionId,
  const int maximumRepairs,
  QString* errorMessage)
{
  constexpr int kMetadataPageSize = 64;
  GcCursorRepairPage result;
  result.afterSessionId = afterSessionId;
  QStringList childTables;
  QStringList counterTables;
  for (const QString& table : {
         QStringLiteral("scan_discovery_journal_candidates"),
         QStringLiteral("scan_discovery_journal_materialization_dispositions"),
         QStringLiteral("scan_discovery_journal_materialization_witness"),
         QStringLiteral("scan_discovery_active_volume_counts"),
         QStringLiteral("scan_discovery_active_volume_count_state"),
         QStringLiteral("scan_discovery_spool_volume_counts"),
         QStringLiteral("scan_discovery_spool_volume_count_state")})
  {
    bool exists = false;
    if (!databaseTableExists(database, table, &exists, errorMessage))
      return std::nullopt;
    if (exists)
    {
      (table.startsWith(QStringLiteral("scan_discovery_active_"))
               || table.startsWith(QStringLiteral("scan_discovery_spool_"))
         ? counterTables
         : childTables)
        .push_back(table);
    }
  }
  const auto hasRows = [&](const QStringList& tables, const qint64 sessionId,
                           bool* present) {
    *present = false;
    for (const QString& table : tables)
    {
      QSqlQuery probe(database);
      if (!probe.prepare(QStringLiteral("SELECT 1 FROM %1 WHERE session_id=? LIMIT 1").arg(table)))
        return fail(probe, errorMessage);
      probe.bindValue(0, sessionId);
      if (!probe.exec())
        return fail(probe, errorMessage);
      if (probe.next())
      {
        *present = true;
        return true;
      }
      if (probe.lastError().isValid())
        return fail(probe, errorMessage);
    }
    return true;
  };
  QSqlQuery page(database);
  // Limit metadata rows before filtering phases: a million finished cursors
  // must not turn a nominally bounded repair probe into a complete scan.
  if (!page.prepare(QStringLiteral(
        "SELECT gc.session_id,gc.phase,session.state FROM scan_discovery_gc_cursor AS gc "
        "JOIN scan_discovery_sessions AS session ON session.id=gc.session_id "
        "WHERE gc.session_id>? ORDER BY gc.session_id LIMIT ?")))
  {
    fail(page, errorMessage);
    return std::nullopt;
  }
  page.bindValue(0, afterSessionId);
  page.bindValue(1, kMetadataPageSize + 1);
  if (!page.exec())
  {
    fail(page, errorMessage);
    return std::nullopt;
  }
  struct Candidate { qint64 id; int phase; int state; };
  QVector<Candidate> candidates;
  while (page.next())
    candidates.push_back({page.value(0).toLongLong(), page.value(1).toInt(), page.value(2).toInt()});
  if (page.lastError().isValid())
  {
    fail(page, errorMessage);
    return std::nullopt;
  }
  page.finish();
  result.moreRemaining = candidates.size() > kMetadataPageSize;
  for (int index = 0; index < qMin(kMetadataPageSize, static_cast<int>(candidates.size())); ++index)
  {
    const Candidate& candidate = candidates.at(index);
    if (candidate.id != currentSessionId && candidate.phase >= 0 && candidate.phase <= 10
        && (candidate.state == 5 || candidate.state == 6))
    {
      // Older startup backfills could recreate completion work after phase 0
      // had drained it. Rewind only retired sessions; the normal eligibility
      // checks still run before any queue or frontier row is deleted.
      bool completionRows = false;
      bool childRows = false;
      bool counterRows = false;
      if ((candidate.state == 6 && candidate.phase > 0
           && !hasRows({QStringLiteral("scan_directory_completion_queue")}, candidate.id, &completionRows))
          || (!completionRows && (candidate.phase == 9 || candidate.phase == 10)
              && !hasRows(childTables, candidate.id, &childRows))
          || (!completionRows && !childRows && candidate.phase == 10
              && !hasRows(counterTables, candidate.id, &counterRows)))
        return std::nullopt;
      if (completionRows || childRows || counterRows)
      {
        if (result.repaired >= maximumRepairs)
        {
          result.moreRemaining = true;
          return result;
        }
        if (!updateSupersededSessionGcCursor(
              database, candidate.id,
              completionRows ? SupersededSessionGcPhase::CompletionQueue
                : childRows ? SupersededSessionGcPhase::Volumes : SupersededSessionGcPhase::Scopes,
              0, {}, errorMessage))
          return std::nullopt;
        ++result.repaired;
        if (result.firstRepairedSessionId == 0)
          result.firstRepairedSessionId = candidate.id;
      }
    }
    result.afterSessionId = candidate.id;
  }
  return result;
}

struct SpoolGcKey final
{
  qint64 directoryId = 0;
  int entryKind = 0;
  QByteArray entryKey;
};

struct GcSpoolPage final
{
  QVector<SpoolGcKey> keys;
  qint64 rowsExamined = 0;
  qint64 projectedWalBytes = 0;
  qint64 compactRows = 0;
  bool budgetExhausted = false;
};

QString compactGcSpoolRowPredicate(const QString& alias)
{
  return QStringLiteral(
    "%1.entry_kind=0 AND %1.relative_path IS NULL "
    "AND typeof(%1.leaf_name)='text' AND length(%1.leaf_name)>0 "
    "AND typeof(%1.entry_key)='blob' AND length(%1.entry_key)>0 "
    "AND length(CAST(%1.leaf_name AS BLOB))+length(%1.entry_key)<=2048")
    .arg(alias);
}

std::optional<GcSpoolPage> selectBudgetedGcSpoolPage(
  QSqlDatabase& database,
  const qint64 sessionId,
  const qint64 afterDirectoryId,
  const bool hasBlobCursor,
  const QByteArray& cursorBlob,
  const int maximumRows,
  const qint64 availableWalBytes,
  const qint64 compactRowCharge,
  QString* errorMessage)
{
  int afterEntryKind = 0;
  QByteArray afterEntryKey;
  QString cursorClause;
  if (hasBlobCursor)
  {
    if (cursorBlob.size() < 2 || static_cast<unsigned char>(cursorBlob.at(0)) > 1U)
    {
      fail(QStringLiteral("The superseded-session garbage-collection cursor is invalid."), errorMessage);
      return std::nullopt;
    }
    afterEntryKind = static_cast<unsigned char>(cursorBlob.at(0));
    afterEntryKey = cursorBlob.mid(1);
    cursorClause = QStringLiteral(" AND (file.directory_id,file.entry_kind,file.entry_key)>(?,?,?)");
  }
  else if (afterDirectoryId > 0)
  {
    cursorClause = QStringLiteral(" AND file.directory_id>?");
  }

  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT file.directory_id,file.entry_kind,file.entry_key,(%1),"
        "CASE WHEN length(file.leaf_name)<=2048 THEN file.leaf_name ELSE NULL END "
        "FROM scan_discovery_file_spool AS file "
        "WHERE file.session_id=?%2 "
        "ORDER BY file.directory_id,file.entry_kind,file.entry_key LIMIT ?")
        .arg(compactGcSpoolRowPredicate(QStringLiteral("file")), cursorClause)))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  const int cappedLimit = (std::min)(maximumRows, kGcFileSubpageRows);
  int bindIndex = 0;
  query.bindValue(bindIndex++, sessionId);
  if (hasBlobCursor)
  {
    query.bindValue(bindIndex++, afterDirectoryId);
    query.bindValue(bindIndex++, afterEntryKind);
    query.bindValue(bindIndex++, afterEntryKey);
  }
  else if (afterDirectoryId > 0)
  {
    query.bindValue(bindIndex++, afterDirectoryId);
  }
  query.bindValue(bindIndex, cappedLimit);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }

  GcSpoolPage page;
  page.keys.reserve(cappedLimit);
  while (query.next())
  {
    ++page.rowsExamined;
    const QByteArray entryKey = query.value(2).toByteArray();
    bool compact = false;
    if (query.value(3).toBool())
    {
      const QString leafName = query.value(4).toString();
      compact = matchesCompactDiscoveryLeafKey(QStringView(leafName), QByteArrayView(entryKey));
    }
    const qint64 charge = compact ? compactRowCharge : 1024LL * 1024LL;
    if (charge > availableWalBytes - page.projectedWalBytes)
    {
      page.budgetExhausted = true;
      break;
    }
    page.keys.push_back(SpoolGcKey{
      .directoryId = query.value(0).toLongLong(),
      .entryKind = query.value(1).toInt(),
      .entryKey = entryKey,
    });
    page.projectedWalBytes += charge;
    page.compactRows += compact ? 1 : 0;
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return page;
}

// Drain these children explicitly before deleting a volume/witness. A cascade
// could otherwise delete an unbounded number of variable-length rows in one
// nominally small volume page. Every selection follows an existing PK/UNIQUE.
std::optional<qint64> deleteGcJournalChildPage(
  QSqlDatabase& database, const qint64 sessionId, const int maximumRows,
  bool* childrenPresent, QString* errorMessage)
{
  *childrenPresent = false;
  struct ChildTable { QString name; QStringList keys; QString order; };
  const QVector<ChildTable> tables{
    {QStringLiteral("scan_discovery_journal_candidates"), {QStringLiteral("id")},
     QStringLiteral("generation,volume_key,source_usn,operation,path_key")},
    {QStringLiteral("scan_discovery_journal_materialization_dispositions"),
     {QStringLiteral("volume_key"), QStringLiteral("queue_id"), QStringLiteral("path_key"),
      QStringLiteral("operation")},
     QStringLiteral("volume_key,queue_id,path_key,operation")},
    {QStringLiteral("scan_discovery_journal_materialization_witness"),
     {QStringLiteral("volume_key")}, QStringLiteral("volume_key")}};
  for (const ChildTable& table : tables)
  {
    bool exists = false;
    if (!databaseTableExists(database, table.name, &exists, errorMessage))
      return std::nullopt;
    if (!exists)
      continue;
    QSqlQuery select(database);
    if (!select.prepare(QStringLiteral("SELECT %1 FROM %2 WHERE session_id=? ORDER BY %3 LIMIT ?")
          .arg(table.keys.join(QLatin1Char(',')), table.name, table.order)))
    {
      fail(select, errorMessage);
      return std::nullopt;
    }
    select.bindValue(0, sessionId);
    select.bindValue(1, std::max(1, maximumRows));
    if (!select.exec())
    {
      fail(select, errorMessage);
      return std::nullopt;
    }
    QVector<QVariantList> page;
    while (select.next())
    {
      QVariantList values;
      for (int index = 0; index < table.keys.size(); ++index)
        values.push_back(select.value(index));
      page.push_back(values);
    }
    if (select.lastError().isValid())
    {
      fail(select, errorMessage);
      return std::nullopt;
    }
    select.finish();
    if (page.isEmpty())
      continue;
    *childrenPresent = true;
    if (maximumRows <= 0)
      return qint64{0};
    QStringList predicates;
    for (const QString& key : table.keys)
      predicates.push_back(key + QStringLiteral("=?"));
    QSqlQuery remove(database);
    if (!remove.prepare(QStringLiteral("DELETE FROM %1 WHERE session_id=? AND %2")
          .arg(table.name, predicates.join(QStringLiteral(" AND ")))))
    {
      fail(remove, errorMessage);
      return std::nullopt;
    }
    for (const QVariantList& values : page)
    {
      remove.bindValue(0, sessionId);
      for (int index = 0; index < values.size(); ++index)
        remove.bindValue(index + 1, values.at(index));
      if (!remove.exec() || remove.numRowsAffected() != 1)
      {
        fail(QStringLiteral("A journal cleanup child row changed during bounded deletion."),
             errorMessage);
        return std::nullopt;
      }
      remove.finish();
    }
    return static_cast<qint64>(page.size());
  }
  return qint64{0};
}

bool deleteBudgetedGcSpoolPage(
  QSqlDatabase& database,
  const qint64 sessionId,
  const GcSpoolPage& page,
  qint64* rowsRemoved,
  QString* errorMessage)
{
  if (rowsRemoved != nullptr)
    *rowsRemoved = 0;
  if (page.keys.isEmpty())
    return true;
  const SpoolGcKey& first = page.keys.constFirst();
  const SpoolGcKey& last = page.keys.constLast();
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "DELETE FROM scan_discovery_file_spool "
        "WHERE session_id=? "
        "AND (directory_id,entry_kind,entry_key)>=(?,?,?) "
        "AND (directory_id,entry_kind,entry_key)<=(?,?,?)")))
    return fail(query, errorMessage);
  query.bindValue(0, sessionId);
  query.bindValue(1, first.directoryId);
  query.bindValue(2, first.entryKind);
  query.bindValue(3, first.entryKey);
  query.bindValue(4, last.directoryId);
  query.bindValue(5, last.entryKind);
  query.bindValue(6, last.entryKey);
  if (!query.exec())
    return fail(query, errorMessage);
  if (query.numRowsAffected() != page.keys.size())
    return fail(
      QStringLiteral("A superseded-session frontier page changed concurrently."), errorMessage);
  if (rowsRemoved != nullptr)
    *rowsRemoved = query.numRowsAffected();
  return true;
}

std::optional<QVector<QByteArray>> selectSupersededSessionVolumePage(
  QSqlDatabase& database,
  const QString& tableName,
  const qint64 sessionId,
  const int maximumRows,
  QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT volume_key FROM %1 WHERE session_id=? ORDER BY volume_key LIMIT ?")
          .arg(tableName)))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, maximumRows);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  QVector<QByteArray> result;
  result.reserve(maximumRows);
  while (query.next())
  {
    result.push_back(query.value(0).toByteArray());
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return result;
}

bool deleteSupersededSessionVolumePage(
  QSqlDatabase& database,
  const QString& tableName,
  const qint64 sessionId,
  const QVector<QByteArray>& volumeKeys,
  qint64* rowsRemoved,
  QString* errorMessage)
{
  if (rowsRemoved != nullptr)
  {
    *rowsRemoved = 0;
  }
  if (volumeKeys.isEmpty())
  {
    return true;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral("DELETE FROM %1 WHERE session_id=? AND volume_key=?")
                       .arg(tableName)))
  {
    return fail(query, errorMessage);
  }
  qint64 removed = 0;
  for (const QByteArray& volumeKey : volumeKeys)
  {
    query.bindValue(0, sessionId);
    query.bindValue(1, volumeKey);
    if (!query.exec() || query.numRowsAffected() != 1)
    {
      return fail(
        query.lastError().text().isEmpty()
          ? QStringLiteral("A superseded-session volume page changed concurrently.")
          : query.lastError().text(),
        errorMessage);
    }
    ++removed;
    query.finish();
  }
  if (rowsRemoved != nullptr)
  {
    *rowsRemoved = removed;
  }
  return true;
}

struct SupersededSessionScopeKey
{
  int kind = 0;
  int ordinal = 0;
};

std::optional<QVector<SupersededSessionScopeKey>> selectSupersededSessionScopePage(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int maximumRows,
  QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT scope_kind,ordinal FROM scan_discovery_scopes "
        "WHERE session_id=? ORDER BY scope_kind,ordinal LIMIT ?")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, maximumRows);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  QVector<SupersededSessionScopeKey> result;
  result.reserve(maximumRows);
  while (query.next())
  {
    result.push_back(SupersededSessionScopeKey{query.value(0).toInt(), query.value(1).toInt()});
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return result;
}

bool deleteSupersededSessionScopePage(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<SupersededSessionScopeKey>& scopes,
  qint64* rowsRemoved,
  QString* errorMessage)
{
  if (rowsRemoved != nullptr)
  {
    *rowsRemoved = 0;
  }
  if (scopes.isEmpty())
  {
    return true;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "DELETE FROM scan_discovery_scopes WHERE session_id=? AND scope_kind=? AND ordinal=?")))
  {
    return fail(query, errorMessage);
  }
  qint64 removed = 0;
  for (const SupersededSessionScopeKey& scope : scopes)
  {
    query.bindValue(0, sessionId);
    query.bindValue(1, scope.kind);
    query.bindValue(2, scope.ordinal);
    if (!query.exec() || query.numRowsAffected() != 1)
    {
      return fail(
        query.lastError().text().isEmpty()
          ? QStringLiteral("A superseded-session scope page changed concurrently.")
          : query.lastError().text(),
        errorMessage);
    }
    ++removed;
    query.finish();
  }
  if (rowsRemoved != nullptr)
  {
    *rowsRemoved = removed;
  }
  return true;
}

std::optional<qint64> deleteSupersededSessionCounterPair(
  QSqlDatabase& database,
  const QString& countsTableName,
  const QString& stateTableName,
  const qint64 sessionId,
  const int maximumRows,
  bool* moreRemaining,
  QString* errorMessage)
{
  if (moreRemaining != nullptr)
  {
    *moreRemaining = false;
  }
  bool countsTableExists = false;
  bool countStateTableExists = false;
  if (!databaseTableExists(database, countsTableName, &countsTableExists, errorMessage)
      || !databaseTableExists(database, stateTableName, &countStateTableExists, errorMessage))
  {
    return std::nullopt;
  }
  if (!countsTableExists && !countStateTableExists)
  {
    return qint64{0};
  }

  qint64 removed = 0;
  if (countsTableExists && maximumRows > 0)
  {
    QSqlQuery countKeys(database);
    if (!countKeys.prepare(QStringLiteral(
          "SELECT volume_key FROM %1 WHERE session_id=? ORDER BY volume_key LIMIT ?")
          .arg(countsTableName)))
    {
      fail(countKeys, errorMessage);
      return std::nullopt;
    }
    countKeys.bindValue(0, sessionId);
    countKeys.bindValue(1, maximumRows);
    if (!countKeys.exec())
    {
      fail(countKeys, errorMessage);
      return std::nullopt;
    }
    QVector<QByteArray> volumeKeys;
    volumeKeys.reserve(maximumRows);
    while (countKeys.next())
    {
      volumeKeys.push_back(countKeys.value(0).toByteArray());
    }
    if (countKeys.lastError().isValid())
    {
      fail(countKeys, errorMessage);
      return std::nullopt;
    }
    countKeys.finish();

    if (!volumeKeys.isEmpty())
    {
      QSqlQuery remove(database);
      if (!remove.prepare(QStringLiteral(
            "DELETE FROM %1 WHERE session_id=? AND volume_key=?").arg(countsTableName)))
      {
        fail(remove, errorMessage);
        return std::nullopt;
      }
      for (const QByteArray& volumeKey : std::as_const(volumeKeys))
      {
        remove.bindValue(0, sessionId);
        remove.bindValue(1, volumeKey);
        if (!remove.exec())
        {
          fail(remove, errorMessage);
          return std::nullopt;
        }
        removed += qMax<qint64>(0, remove.numRowsAffected());
        remove.finish();
      }
    }
  }

  // The marker is one additional row. Remove it only after all per-volume
  // counters are gone, and only if the bounded page still has capacity.
  if (countStateTableExists && removed < maximumRows)
  {
    bool countsRemain = false;
    if (countsTableExists)
    {
      QSqlQuery countProbe(database);
      if (!countProbe.prepare(QStringLiteral(
            "SELECT EXISTS(SELECT 1 FROM %1 WHERE session_id=?)").arg(countsTableName)))
      {
        fail(countProbe, errorMessage);
        return std::nullopt;
      }
      countProbe.bindValue(0, sessionId);
      if (!countProbe.exec() || !countProbe.next())
      {
        fail(countProbe, errorMessage);
        return std::nullopt;
      }
      countsRemain = countProbe.value(0).toBool();
    }
    if (!countsRemain)
    {
      QSqlQuery removeState(database);
      if (!removeState.prepare(
            QStringLiteral("DELETE FROM %1 WHERE session_id=?").arg(stateTableName)))
      {
        fail(removeState, errorMessage);
        return std::nullopt;
      }
      removeState.bindValue(0, sessionId);
      if (!removeState.exec())
      {
        fail(removeState, errorMessage);
        return std::nullopt;
      }
      removed += qMax<qint64>(0, removeState.numRowsAffected());
    }
  }

  bool remains = false;
  if (countsTableExists)
  {
    QSqlQuery probe(database);
    if (!probe.prepare(QStringLiteral(
          "SELECT EXISTS(SELECT 1 FROM %1 WHERE session_id=?)").arg(countsTableName)))
    {
      fail(probe, errorMessage);
      return std::nullopt;
    }
    probe.bindValue(0, sessionId);
    if (!probe.exec() || !probe.next())
    {
      fail(probe, errorMessage);
      return std::nullopt;
    }
    remains = probe.value(0).toBool();
  }
  if (countStateTableExists && !remains)
  {
    QSqlQuery probe(database);
    if (!probe.prepare(QStringLiteral(
          "SELECT EXISTS(SELECT 1 FROM %1 WHERE session_id=?)").arg(stateTableName)))
    {
      fail(probe, errorMessage);
      return std::nullopt;
    }
    probe.bindValue(0, sessionId);
    if (!probe.exec() || !probe.next())
    {
      fail(probe, errorMessage);
      return std::nullopt;
    }
    remains = probe.value(0).toBool();
  }
  if (moreRemaining != nullptr)
  {
    *moreRemaining = remains;
  }
  return removed;
}

std::optional<qint64> deleteSupersededSessionActiveCounterPage(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int maximumRows,
  bool* moreRemaining,
  QString* errorMessage)
{
  if (moreRemaining != nullptr)
  {
    *moreRemaining = false;
  }
  if (sessionId <= 0 || maximumRows <= 0)
  {
    fail(
      QStringLiteral("The active-candidate counter cleanup request is invalid."), errorMessage);
    return std::nullopt;
  }

  bool activeRemains = false;
  const auto activeRemoved = deleteSupersededSessionCounterPair(
    database,
    QStringLiteral("scan_discovery_active_volume_counts"),
    QStringLiteral("scan_discovery_active_volume_count_state"),
    sessionId,
    maximumRows,
    &activeRemains,
    errorMessage);
  if (!activeRemoved.has_value())
  {
    return std::nullopt;
  }
  const int remainingBudget = std::max(0, maximumRows - static_cast<int>(*activeRemoved));
  bool spoolRemains = false;
  const auto spoolRemoved = deleteSupersededSessionCounterPair(
    database,
    QStringLiteral("scan_discovery_spool_volume_counts"),
    QStringLiteral("scan_discovery_spool_volume_count_state"),
    sessionId,
    remainingBudget,
    &spoolRemains,
    errorMessage);
  if (!spoolRemoved.has_value())
  {
    return std::nullopt;
  }
  if (moreRemaining != nullptr)
  {
    *moreRemaining = activeRemains || spoolRemains;
  }
  return *activeRemoved + *spoolRemoved;
}

std::optional<DiscoverySession> readSession(QSqlQuery& query)
{
  if (!query.next())
  {
    return std::nullopt;
  }
  DiscoverySession session;
  session.id = query.value(0).toLongLong();
  session.configurationDigest = query.value(1).toByteArray();
  session.generation = query.value(2).toInt();
  session.state = static_cast<DiscoverySessionState>(query.value(3).toInt());
  session.coverage = static_cast<DiscoveryCoverageState>(query.value(4).toInt());
  session.mediaMode = static_cast<MediaMode>(query.value(5).toInt());
  session.authorizationEpoch = query.value(6).toULongLong();
  session.discoveredCandidates = qMax<qint64>(0, query.value(7).toLongLong());
  session.candidatePlanState = static_cast<DiscoveryCandidatePlanState>(
    qBound(0, query.value(8).toInt(), 2));
  session.candidateCountValid = query.value(9).toBool();
  session.uniqueCheckedCount = qMax<qint64>(0, query.value(10).toLongLong());
  session.uniqueCheckedCountValid = query.value(11).toBool();
  return session;
}

}  // namespace

std::optional<DiscoverySession> DurableScanState::findCompatibleSession(
  const QSqlDatabase& database, const QByteArray& configurationDigest, QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT id, configuration_digest, generation, state, coverage_state, media_mode, "
        "authorization_epoch, discovered_candidates, candidate_plan_state, "
        "candidate_count_valid, unique_checked_count, "
        "unique_checked_count_valid FROM scan_discovery_sessions "
        "WHERE configuration_digest = ? AND state <> 6 "
        "AND NOT EXISTS(SELECT 1 FROM scan_discovery_gc_cursor AS gc "
        "WHERE gc.session_id=scan_discovery_sessions.id) "
        "ORDER BY generation DESC, id DESC LIMIT 1")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, configurationDigest);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return readSession(query);
}

bool DurableScanState::rebindCompatibleSessionAuthorization(
  QSqlDatabase& database,
  const DiscoverySession& expectedSession,
  const quint64 authorizationEpoch,
  QString* errorMessage)
{
  if (expectedSession.id <= 0 || expectedSession.generation <= 0
      || expectedSession.configurationDigest.size() != 32)
  {
    return fail(QStringLiteral("The compatible discovery session identity is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }

  QSqlQuery session(database);
  if (!session.prepare(QStringLiteral(
        "UPDATE scan_discovery_sessions SET authorization_epoch=?,updated_ms=? "
        "WHERE id=? AND generation=? AND authorization_epoch=? "
        "AND configuration_digest=? AND state<>6 "
        "AND NOT EXISTS(SELECT 1 FROM scan_discovery_sessions AS newer "
        "WHERE newer.configuration_digest=? AND newer.state<>6 "
        "AND (newer.generation>? OR (newer.generation=? AND newer.id>?)))")))
  {
    return rollback(database, session, errorMessage);
  }
  session.addBindValue(QVariant::fromValue<qulonglong>(authorizationEpoch));
  session.addBindValue(nowMs());
  session.addBindValue(expectedSession.id);
  session.addBindValue(expectedSession.generation);
  session.addBindValue(QVariant::fromValue<qulonglong>(expectedSession.authorizationEpoch));
  session.addBindValue(expectedSession.configurationDigest);
  session.addBindValue(expectedSession.configurationDigest);
  session.addBindValue(expectedSession.generation);
  session.addBindValue(expectedSession.generation);
  session.addBindValue(expectedSession.id);
  if (!session.exec() || session.numRowsAffected() != 1)
  {
    return rollback(
      database,
      session.lastError().text().isEmpty()
        ? QStringLiteral("The compatible discovery session identity is stale.")
        : session.lastError().text(),
      errorMessage);
  }
  session.finish();

  // A resumed materializer retains its fixed endpoint, durable cursor and
  // dispositions. Transfer only witnesses of the exact previous owner so a
  // stale or mismatched witness cannot be made authoritative by this handoff.
  QSqlQuery witnesses(database);
  if (!witnesses.prepare(QStringLiteral(
        "UPDATE scan_discovery_journal_materialization_witness SET authorization_epoch=? "
        "WHERE session_id=? AND generation=? AND authorization_epoch=? "
        "AND configuration_digest=?")))
  {
    return rollback(database, witnesses, errorMessage);
  }
  witnesses.addBindValue(QVariant::fromValue<qulonglong>(authorizationEpoch));
  witnesses.addBindValue(expectedSession.id);
  witnesses.addBindValue(expectedSession.generation);
  witnesses.addBindValue(QVariant::fromValue<qulonglong>(expectedSession.authorizationEpoch));
  witnesses.addBindValue(expectedSession.configurationDigest);
  if (!witnesses.exec())
  {
    return rollback(database, witnesses, errorMessage);
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

std::optional<ExcludedWorkRepairSessionResolution>
  DurableScanState::resolveExcludedWorkRepairSession(
    const QSqlDatabase& database,
    const QByteArray& configurationDigest,
    QString* errorMessage)
{
  if (configurationDigest.size() != 32)
  {
    fail(QStringLiteral("The excluded-work repair configuration digest is invalid."), errorMessage);
    return std::nullopt;
  }

  QSqlQuery newest(database);
  if (!newest.prepare(QStringLiteral(
        "SELECT MAX(generation) FROM scan_discovery_sessions "
        "WHERE configuration_digest = ? AND state <> 6")))
  {
    fail(newest, errorMessage);
    return std::nullopt;
  }
  newest.bindValue(0, configurationDigest);
  if (!newest.exec() || !newest.next())
  {
    fail(newest, errorMessage);
    return std::nullopt;
  }
  if (newest.value(0).isNull())
  {
    return ExcludedWorkRepairSessionResolution{
      .status = ExcludedWorkRepairSessionStatus::NotApplicable,
      .session = std::nullopt,
      .detail = QStringLiteral(
        "No durable discovery session matches the current scan configuration."),
    };
  }
  const int generation = newest.value(0).toInt();

  QSqlQuery ties(database);
  if (!ties.prepare(QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_sessions "
        "WHERE configuration_digest = ? AND generation = ? AND state <> 6")))
  {
    fail(ties, errorMessage);
    return std::nullopt;
  }
  ties.bindValue(0, configurationDigest);
  ties.bindValue(1, generation);
  if (!ties.exec() || !ties.next())
  {
    fail(ties, errorMessage);
    return std::nullopt;
  }
  if (ties.value(0).toLongLong() != 1)
  {
    return ExcludedWorkRepairSessionResolution{
      .status = ExcludedWorkRepairSessionStatus::Ambiguous,
      .session = std::nullopt,
      .detail = QStringLiteral(
        "Multiple durable discovery sessions share the newest compatible generation."),
    };
  }

  QSqlQuery candidate(database);
  if (!candidate.prepare(QStringLiteral(
        "SELECT id, configuration_digest, generation, state, coverage_state, media_mode, "
        "authorization_epoch, discovered_candidates, candidate_plan_state, "
        "candidate_count_valid, unique_checked_count, "
        "unique_checked_count_valid FROM scan_discovery_sessions "
        "WHERE configuration_digest = ? AND generation = ? AND state <> 6 "
        "ORDER BY id DESC LIMIT 1")))
  {
    fail(candidate, errorMessage);
    return std::nullopt;
  }
  candidate.bindValue(0, configurationDigest);
  candidate.bindValue(1, generation);
  if (!candidate.exec())
  {
    fail(candidate, errorMessage);
    return std::nullopt;
  }
  const auto session = readSession(candidate);
  if (!session)
  {
    fail(
      QStringLiteral("The newest compatible discovery session could not be read."),
      errorMessage);
    return std::nullopt;
  }
  return ExcludedWorkRepairSessionResolution{
    .status = ExcludedWorkRepairSessionStatus::Ready,
    .session = session,
    .detail = QStringLiteral("The newest compatible discovery session is authoritative."),
  };
}

std::optional<DiscoverySession>
  DurableScanState::latestSession(const QSqlDatabase& database, QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.exec(QStringLiteral(
        "SELECT id, configuration_digest, generation, state, coverage_state, media_mode, "
        "authorization_epoch, discovered_candidates, candidate_plan_state, "
        "candidate_count_valid, unique_checked_count, "
        "unique_checked_count_valid FROM scan_discovery_sessions "
        "WHERE state <> 6 ORDER BY generation DESC, id DESC LIMIT 1")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return readSession(query);
}

std::optional<StorageRetentionPage> DurableScanState::inspectStorageRetention(
  QSqlDatabase& database, const qint64 beforeSessionId, const int maximumSessions,
  QString* errorMessage)
{
  if (beforeSessionId < 0 || maximumSessions < 1
      || maximumSessions > kMaximumStorageRetentionSessions)
  {
    fail(QStringLiteral("The retained-scan page is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  bool committed = false;
  const auto snapshot = qScopeGuard([&]() {
    if (!committed)
      database.rollback();
  });
  const auto failed = [&](const QSqlQuery& query) -> std::optional<StorageRetentionPage> {
    fail(query, errorMessage);
    return std::nullopt;
  };

  StorageRetentionPage page;
  page.beforeSessionId = beforeSessionId;
  page.measuredAtMs = nowMs();
  qint64 currentSessionId = 0;
  QSqlQuery current(database);
  // Match the cleanup owner's selection, including a newer completed scan
  // coexisting with an older still-resumable generation.
  if (!current.exec(QStringLiteral(
        "SELECT id FROM scan_discovery_sessions WHERE state<>6 "
        "ORDER BY CASE WHEN state BETWEEN 0 AND 4 THEN 0 ELSE 1 END, generation DESC, id DESC "
        "LIMIT 1")))
    return failed(current);
  if (current.next())
    currentSessionId = current.value(0).toLongLong();
  if (current.lastError().isValid())
    return failed(current);
  current.finish();

  QVector<QString> included;
  QVector<QString> excluded;
  if (currentSessionId > 0
      && (!loadScopeLocators(database, currentSessionId, 0, &included, errorMessage, 512)
          || !loadScopeLocators(database, currentSessionId, 1, &excluded, errorMessage, 512)))
    return std::nullopt;

  QSqlQuery candidates(database);
  if (!candidates.prepare(QStringLiteral(
        "SELECT session.id,session.state,session.created_ms,session.candidate_plan_state,"
        "session.candidate_count_valid,gc.session_id "
        "FROM scan_discovery_sessions AS session "
        "LEFT JOIN scan_discovery_gc_cursor AS gc ON gc.session_id=session.id "
        "WHERE session.id<? ORDER BY session.id DESC LIMIT ?")))
    return failed(candidates);
  candidates.bindValue(0, beforeSessionId > 0
    ? beforeSessionId : std::numeric_limits<qint64>::max());
  candidates.bindValue(1, maximumSessions + 1);
  if (!candidates.exec())
    return failed(candidates);
  QVector<QVariantList> metadata;
  while (candidates.next())
  {
    QVariantList values;
    for (int column = 0; column < 6; ++column)
      values.push_back(candidates.value(column));
    metadata.push_back(std::move(values));
  }
  if (candidates.lastError().isValid())
    return failed(candidates);
  candidates.finish();
  page.moreAvailable = metadata.size() > maximumSessions;

  for (int index = 0; index < qMin(maximumSessions, static_cast<int>(metadata.size())); ++index)
  {
    const auto& values = metadata.at(index);
    StorageRetainedSession row;
    row.sessionId = values.at(0).toLongLong();
    row.createdMs = values.at(2).toLongLong();
    page.nextBeforeSessionId = row.sessionId;
    bool hasFrontier = false;
    if (!sessionHasRetirableFrontier(database, row.sessionId, &hasFrontier, errorMessage))
      return std::nullopt;
    if (!hasFrontier)
      continue;

    QSqlQuery scopes(database);
    if (!scopes.prepare(QStringLiteral(
          "SELECT locator FROM scan_discovery_scopes "
          "WHERE session_id=? AND scope_kind=0 AND enabled=1 ORDER BY ordinal LIMIT 3")))
      return failed(scopes);
    scopes.bindValue(0, row.sessionId);
    if (!scopes.exec())
      return failed(scopes);
    int examinedScopes = 0;
    while (scopes.next())
    {
      ++examinedScopes;
      const QString locator = scopes.value(0).toString();
      if (isIntrinsicProtectedRootPath(locator.toStdWString()))
        continue;
      if (row.scopes.size() < 2)
        row.scopes.push_back(locator);
      else
        row.moreScopes = true;
    }
    if (scopes.lastError().isValid())
      return failed(scopes);
    row.moreScopes = row.moreScopes || examinedScopes == 3;
    scopes.finish();

    const int state = values.at(1).toInt();
    if (row.sessionId == currentSessionId && state < 5)
      row.reason = StorageRetentionReason::CurrentScan;
    else if (currentSessionId == 0 || (state == 6 && values.at(5).isNull()))
      row.reason = StorageRetentionReason::RecoveryState;
    else
    {
      bool leased = false;
      bool issue = false;
      bool incomplete = false;
      QString issueScope;
      if (!sessionRetirementBlockers(
            database, row.sessionId, &leased,
            row.sessionId == currentSessionId ? &issue : nullptr, errorMessage,
            included.isEmpty() ? nullptr : &included,
            excluded.isEmpty() ? nullptr : &excluded, 128, &incomplete, &issueScope))
        return std::nullopt;
      if (leased)
        row.reason = StorageRetentionReason::ActiveLease;
      else if (issue)
      {
        row.reason = StorageRetentionReason::ScanIssues;
        if (!issueScope.isEmpty() && !isIntrinsicProtectedRootPath(issueScope.toStdWString()))
        {
          row.scopes.removeAll(issueScope);
          row.scopes.prepend(issueScope);
          if (row.scopes.size() > 2)
          {
            row.scopes.removeLast();
            row.moreScopes = true;
          }
        }
      }
      else if (incomplete)
        row.reason = StorageRetentionReason::InspectionIncomplete;
      else if (row.sessionId == currentSessionId && state == 5)
      {
        bool completionPending = values.at(3).toInt() != 1 || values.at(4).toInt() != 1;
        if (!completionPending)
        {
          QSqlQuery active(database);
          if (!active.prepare(completedSessionActiveWorkSql()))
            return failed(active);
          for (int bind = 0; bind < 8; ++bind)
            active.bindValue(bind, row.sessionId);
          if (!active.exec() || !active.next())
            return failed(active);
          completionPending = active.value(0).toBool();
          active.finish();
          QSqlQuery pending(database);
          if (!pending.prepare(QStringLiteral(
                "SELECT EXISTS(SELECT 1 FROM scan_change_queue "
                "INDEXED BY idx_scan_change_queue_pending WHERE session_id=? AND state=0)")))
            return failed(pending);
          pending.bindValue(0, row.sessionId);
          if (!pending.exec() || !pending.next())
            return failed(pending);
          completionPending = completionPending || pending.value(0).toBool();
        }
        row.reason = completionPending ? StorageRetentionReason::CompletionPending
                                       : StorageRetentionReason::CleanupPending;
      }
      else
        row.reason = StorageRetentionReason::CleanupPending;
    }
    page.sessions.push_back(std::move(row));
  }
  if (!database.commit())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  committed = true;
  page.available = true;
  return page;
}

std::optional<SupersededSessionGcResult> DurableScanState::retireSupersededSessions(
  QSqlDatabase& database,
  const qint64 requestedCurrentSessionId,
  const int maximumRows,
  QString* errorMessage,
  const qint64 maximumWalBytes,
  SupersededSessionGcContinuation* continuation,
  const qint64 walGrowthBudgetBytes)
{
  if (maximumRows <= 0)
  {
    fail(
      QStringLiteral("The superseded-session garbage-collection batch must be positive."),
      errorMessage);
    return std::nullopt;
  }
  QElapsedTimer writerQuantum;
  writerQuantum.start();
  const int rowLimit = std::clamp(maximumRows, 1, kMaximumSupersededSessionGcRows);
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto rollbackWith = [&](const QString& message)
    -> std::optional<SupersededSessionGcResult> {
    rollback(database, message, errorMessage);
    return std::nullopt;
  };

  qint64 currentSessionId = requestedCurrentSessionId;
  int currentState = -1;
  if (currentSessionId <= 0)
  {
    QSqlQuery current(database);
    if (!current.exec(QStringLiteral(
          "SELECT id,state FROM scan_discovery_sessions WHERE state<>6 "
          "ORDER BY CASE WHEN state BETWEEN 0 AND 4 THEN 0 ELSE 1 END, generation DESC, id DESC "
          "LIMIT 1")))
    {
      return rollbackWith(current.lastError().text());
    }
    if (current.next())
    {
      currentSessionId = current.value(0).toLongLong();
      currentState = current.value(1).toInt();
    }
    else if (current.lastError().isValid())
    {
      return rollbackWith(current.lastError().text());
    }
  }
  else
  {
    QSqlQuery current(database);
    if (!current.prepare(QStringLiteral(
          "SELECT state FROM scan_discovery_sessions WHERE id=?")))
    {
      return rollbackWith(current.lastError().text());
    }
    current.bindValue(0, currentSessionId);
    if (!current.exec())
    {
      return rollbackWith(current.lastError().text());
    }
    if (!current.next())
    {
      return rollbackWith(QStringLiteral("The current discovery session could not be found."));
    }
    currentState = current.value(0).toInt();
  }

  qint64 initialWalBytes = 0;
  qint64 projectedWalBytes = 0;
  SupersededSessionGcResult result;
  result.currentSessionId = currentSessionId;
  SupersededSessionGcContinuation sweep = continuation != nullptr
    ? *continuation : SupersededSessionGcContinuation{};
  if (sweep.currentSessionId != currentSessionId)
    sweep = {};
  sweep.currentSessionId = currentSessionId;
  bool restartRetirementAfterCommit = false;
  bool dirtyCursor = false;
  qint64 dirtyCursorSessionId = 0;
  SupersededSessionGcCursor dirtyCursorState;
  const auto recordDirtyCursor =
    [&](const qint64 sessionId, const SupersededSessionGcCursor& state) {
      dirtyCursor = true;
      dirtyCursorSessionId = sessionId;
      dirtyCursorState = state;
    };
  const auto clearDirtyCursor = [&]() { dirtyCursor = false; };
  const qint64 writerQuantumMs =
    walGrowthBudgetBytes > kSupersededSessionGcWalBudgetBytes ? kGcIdleWriterQuantumMs
                                                             : kGcWriterQuantumMs;
  const auto commitResult = [&]() -> std::optional<SupersededSessionGcResult> {
    if (dirtyCursor
        && !updateSupersededSessionGcCursor(
          database, dirtyCursorSessionId, dirtyCursorState.phase,
          dirtyCursorState.numeric, dirtyCursorState.blob, errorMessage))
    {
      return rollbackWith(
        errorMessage != nullptr && !errorMessage->isEmpty()
          ? *errorMessage
          : QStringLiteral("Failed to flush the garbage-collection cursor."));
    }
    result.projectedWalGrowthBytes = std::max<qint64>(0, projectedWalBytes - initialWalBytes);
    result.auditMoreRemaining = result.auditMoreRemaining
                               || !sweep.auditComplete || !sweep.retirementComplete;
    result.moreRemaining = result.moreRemaining || result.auditMoreRemaining;
    if (!database.commit())
      return rollbackWith(database.lastError().text());
    if (restartRetirementAfterCommit)
    {
      sweep.retirementAfterSessionId = 0;
      sweep.retirementComplete = false;
    }
    // An aborted transaction must never advance the caller's metadata cursor.
    if (continuation != nullptr)
      *continuation = sweep;
    result.elapsedMs = writerQuantum.elapsed();
    return result;
  };
  if (currentSessionId <= 0)
  {
    if (!database.commit())
    {
      return rollbackWith(database.lastError().text());
    }
    result.elapsedMs = writerQuantum.elapsed();
    return result;
  }
  if (currentState < 0 || currentState > 5)
  {
    return rollbackWith(QStringLiteral("The current discovery session is retired or invalid."));
  }

  QString walInspectionError;
  const std::optional<qint64> walBytes = databaseWalBytes(database, &walInspectionError);
  if (!walBytes.has_value())
  {
    return rollbackWith(
      walInspectionError.isEmpty()
        ? QStringLiteral("The database WAL size is unavailable for bounded cleanup.")
        : walInspectionError);
  }
  // Measure before changing session metadata.  Retiring a large collection of
  // configurations is itself WAL-producing work and must share the same
  // projected growth-budget/512 MiB admission as child-frontier deletion.
  const qint64 walCap = maximumWalBytes > 0
                          ? maximumWalBytes
                          : (walBytes.has_value()
                               ? std::min(
                                   saturatingAdd(*walBytes, gcWalGrowthBudget(walGrowthBudgetBytes)),
                                   kMaximumWalBytesBeforePassiveCheckpoint)
                               : 0);
  initialWalBytes = *walBytes;
  projectedWalBytes = initialWalBytes;
  if (!sweep.auditComplete)
  {
    const int repairLimit = static_cast<int>(std::clamp<qint64>(
      (walCap - projectedWalBytes) / kSupersededSessionGcWalBytesPerRow, 0, rowLimit));
    const auto repair = repairLateGcCursorPage(
      database, currentSessionId, sweep.auditAfterSessionId, repairLimit, errorMessage);
    if (!repair.has_value())
    {
      database.rollback();
      return std::nullopt;
    }
    sweep.auditAfterSessionId = repair->afterSessionId;
    sweep.auditComplete = !repair->moreRemaining;
    projectedWalBytes = saturatingAdd(
      projectedWalBytes, repair->repaired * kSupersededSessionGcWalBytesPerRow);
    if (repair->repaired > 0)
      sweep.afterSessionId = std::min(sweep.afterSessionId, repair->firstRepairedSessionId - 1);
  }
  int retirementLimit = rowLimit;
  if (walBytes.has_value())
  {
    const qint64 availableWalBytes =
      projectedWalBytes >= walCap ? 0 : walCap - projectedWalBytes;
    retirementLimit = static_cast<int>(std::clamp<qint64>(
      availableWalBytes / kSupersededSessionGcWalBytesPerRow, 0, rowLimit));
  }

  if (retirementLimit <= 0)
  {
    QSqlQuery leaseCandidates(database);
    if (!leaseCandidates.prepare(QStringLiteral(
          "SELECT id,state FROM scan_discovery_sessions WHERE id>? ORDER BY id LIMIT 64")))
    {
      return rollbackWith(leaseCandidates.lastError().text());
    }
    leaseCandidates.bindValue(0, 0);
    if (!leaseCandidates.exec())
    {
      return rollbackWith(leaseCandidates.lastError().text());
    }
    while (leaseCandidates.next())
    {
      if (leaseCandidates.value(0).toLongLong() == currentSessionId
          || leaseCandidates.value(1).toInt() > 5)
        continue;
      bool activeLease = false;
      if (!sessionRetirementBlockers(
            database,
            leaseCandidates.value(0).toLongLong(),
            &activeLease,
            nullptr,
            errorMessage))
      {
        database.rollback();
        return std::nullopt;
      }
      if (activeLease)
      {
        result.blockedByLease = true;
      }
      if (result.blockedByLease)
      {
        break;
      }
    }
    if (leaseCandidates.lastError().isValid())
    {
      return rollbackWith(leaseCandidates.lastError().text());
    }

    bool workRemains = continuation != nullptr;
    if (continuation == nullptr && !supersededSessionGcWorkRemains(
          database, currentSessionId, &workRemains, errorMessage))
    {
      database.rollback();
      return std::nullopt;
    }
    result.moreRemaining = workRemains || !sweep.auditComplete || !sweep.retirementComplete;
    result.blockedByWal = result.moreRemaining && !result.blockedByLease;
    return commitResult();
  }

  qint64 sessionsRetired = 0;
  bool blockedByLease = false;
  if (!sweep.retirementComplete && !markSupersededSessionsInTransaction(
        database,
        currentSessionId,
        &sessionsRetired,
        &blockedByLease,
        retirementLimit,
        errorMessage,
        &sweep))
  {
    database.rollback();
    return std::nullopt;
  }
  result.sessionsRetired = sessionsRetired;
  sweep.sawBlockedByLease = sweep.sawBlockedByLease || blockedByLease;

  // An explicit cap is an absolute caller-provided limit (the tests use a
  // tiny value to exercise the admission stop).  Otherwise keep each
  // maintenance transaction to a 16 MiB projected growth budget, while
  // retaining the existing global passive-checkpoint ceiling as a hard upper
  // bound when a large WAL is already present.
  if (walBytes.has_value())
  {
    projectedWalBytes = saturatingAdd(
      projectedWalBytes,
      saturatingAdd(0, sessionsRetired * kSupersededSessionGcWalBytesPerRow));
  }
  int remainingRows = rowLimit;
  const auto compactRowCharge = compactGcWalBytesPerRow(database, errorMessage);
  if (!compactRowCharge.has_value())
  {
    database.rollback();
    return std::nullopt;
  }
  const auto availableRows = [&](const SupersededSessionGcPhase phase) {
    if (!walBytes.has_value())
    {
      return remainingRows;
    }
    if (projectedWalBytes >= walCap)
    {
      return 0;
    }
    const qint64 availableBytes = walCap - projectedWalBytes;
    const qint64 minimumCharge = phase == SupersededSessionGcPhase::FileSpool
                                || phase == SupersededSessionGcPhase::DiscoveryFiles
      ? std::min(*compactRowCharge, 1024LL * 1024LL)
      : supersededSessionGcWalBytesPerRow(phase);
    const qint64 walRows = availableBytes / minimumCharge;
    return static_cast<int>(std::clamp<qint64>(walRows, 0, remainingRows));
  };

  QSqlQuery retired(database);
  if (!retired.prepare(QStringLiteral(
        "SELECT gc.session_id,gc.phase,gc.table_name,gc.cursor_kind,"
        "gc.last_numeric_key,gc.last_blob_key,session.state "
        "FROM scan_discovery_gc_cursor AS gc "
        "JOIN scan_discovery_sessions AS session ON session.id=gc.session_id "
        "WHERE gc.session_id>? ORDER BY gc.session_id LIMIT 65")))
  {
    return rollbackWith(retired.lastError().text());
  }
  retired.bindValue(0, sweep.afterSessionId);
  if (!retired.exec())
  {
    return rollbackWith(retired.lastError().text());
  }
  QVector<QVariantList> retiredPage;
  while (retired.next())
  {
    QVariantList values;
    for (int column = 0; column < 7; ++column)
      values.push_back(retired.value(column));
    retiredPage.push_back(values);
  }
  if (retired.lastError().isValid())
    return rollbackWith(retired.lastError().text());
  retired.finish();
  QVariantList selected;
  bool eligibilityMore = retiredPage.size() > 64;
  for (int index = 0; index < qMin(64, static_cast<int>(retiredPage.size())); ++index)
  {
    const QVariantList& values = retiredPage.at(index);
    const qint64 sessionId = values.at(0).toLongLong();
    const int state = values.at(6).toInt();
    sweep.afterSessionId = sessionId;
    if (sessionId == currentSessionId || (state != 5 && state != 6)
        || values.at(1).toInt() == static_cast<int>(SupersededSessionGcPhase::Finished))
      continue;
    bool activeLease = false;
    if (!sessionRetirementBlockers(
          database, sessionId, &activeLease, nullptr, errorMessage))
    {
      database.rollback();
      return std::nullopt;
    }
    sweep.sawBlockedByLease = sweep.sawBlockedByLease || activeLease;
    if (activeLease)
      continue;
    selected = values;
    // Keep locality on this session until its bounded page is blocked or done.
    sweep.afterSessionId = sessionId - 1;
    eligibilityMore = index + 1 < retiredPage.size();
    break;
  }
  if (selected.isEmpty())
  {
    result.auditMoreRemaining = eligibilityMore;
    if (!eligibilityMore)
    {
      result.blockedByLease = sweep.sawBlockedByLease;
      result.blockedByUnresolvedIssues = sweep.sawBlockedByUnresolvedIssues;
      result.blockedByDependencies = sweep.sawBlockedByDependencies;
      sweep.afterSessionId = 0;
      sweep.sawBlockedByLease = false;
      sweep.sawBlockedByUnresolvedIssues = false;
      sweep.sawBlockedByDependencies = false;
      // A later retry must recheck held, not-yet-retired configurations too.
      if (sweep.retirementComplete
          && (result.blockedByLease || result.blockedByUnresolvedIssues))
      {
        restartRetirementAfterCommit = true;
      }
    }
    bool workRemains = eligibilityMore || result.blockedByLease
                       || result.blockedByUnresolvedIssues || result.blockedByDependencies;
    if (continuation == nullptr && !supersededSessionGcWorkRemains(
          database, currentSessionId, &workRemains, errorMessage))
    {
      database.rollback();
      return std::nullopt;
    }
    result.moreRemaining = workRemains;
    if (!workRemains)
    {
      result.blockedByLease = false;
      result.blockedByUnresolvedIssues = false;
      result.blockedByDependencies = false;
      restartRetirementAfterCommit = false;
    }
    return commitResult();
  }

  result.sessionId = selected.at(0).toLongLong();
  const int phaseValue = selected.at(1).toInt();
  if (
    phaseValue < static_cast<int>(SupersededSessionGcPhase::CompletionQueue)
    || phaseValue > static_cast<int>(SupersededSessionGcPhase::Finished))
  {
    return rollbackWith(
      QStringLiteral("The superseded-session garbage-collection cursor is invalid."));
  }
  SupersededSessionGcCursor cursor;
  cursor.phase = static_cast<SupersededSessionGcPhase>(phaseValue);
  const QString persistedTable = selected.at(2).toString();
  const int cursorKind = selected.at(3).toInt();
  cursor.numeric = selected.at(4).toLongLong();
  cursor.blob = selected.at(5).toByteArray();
  cursor.blobCursor = cursorKind == 1;
  if (
    persistedTable != supersededSessionGcTableName(cursor.phase)
    || (cursorKind != 0 && cursorKind != 1) || cursor.numeric < 0
    || (cursor.blobCursor && cursor.blob.isEmpty())
    || (!cursor.blobCursor && !cursor.blob.isEmpty()))
  {
    return rollbackWith(
      QStringLiteral("The superseded-session garbage-collection cursor is invalid."));
  }
  result.phase = static_cast<int>(cursor.phase);
  result.cursor = cursor.numeric;

  const auto nextPhase = [&](const SupersededSessionGcPhase phase) {
    cursor.phase = phase;
    cursor.numeric = 0;
    cursor.blob.clear();
    cursor.blobCursor = false;
    result.phase = static_cast<int>(phase);
    result.cursor = 0;
    clearDirtyCursor();
    return updateSupersededSessionGcCursor(
      database, result.sessionId, phase, 0, {}, errorMessage);
  };
  const auto recordRemoval = [&](const qint64 removed, const qint64 rowCharge = 0) {
    result.rowsRemoved += removed;
    result.rowsExamined += removed;
    remainingRows -= static_cast<int>(qMin<qint64>(removed, remainingRows));
    if (walBytes.has_value())
    {
      projectedWalBytes = saturatingAdd(
        projectedWalBytes,
        saturatingMultiplyNonNegative(
          removed, rowCharge > 0 ? rowCharge : supersededSessionGcWalBytesPerRow(cursor.phase)));
    }
  };
  const auto sessionHasRows = [&](const QString& tableName) {
    return sessionTableHasRows(database, tableName, result.sessionId, errorMessage);
  };
  std::optional<bool> sessionHasCloudWork;
  std::optional<bool> sessionHasFiles;
  std::optional<bool> sessionHasSpool;
  std::optional<bool> sessionHasCompletionQueue;
  bool spoolCountersSilenced = false;

  while (cursor.phase != SupersededSessionGcPhase::Finished)
  {
    if (remainingRows <= 0)
    {
      result.reachedRowLimit = true;
      result.moreRemaining = true;
      break;
    }
    if (result.rowsRemoved > 0 && writerQuantum.elapsed() >= writerQuantumMs)
    {
      result.yieldedByTime = true;
      result.moreRemaining = true;
      break;
    }
    // Eligibility was checked when this cursor was selected in this same
    // transaction. No other writer can add a lease/issue between its pages;
    // repeating the scope/lease probes here adds work without extra safety.
    const int pageLimit = availableRows(cursor.phase);
    if (pageLimit <= 0)
    {
      result.blockedByWal = walBytes.has_value();
      result.moreRemaining = true;
      break;
    }

    switch (cursor.phase)
    {
      case SupersededSessionGcPhase::CompletionQueue:
      {
        const auto page = selectSupersededSessionNumericPage(
          database,
          QStringLiteral("scan_directory_completion_queue"),
          QStringLiteral("directory_id"),
          result.sessionId,
          0,
          pageLimit,
          {},
          false,
          errorMessage);
        if (!page.has_value())
        {
          database.rollback();
          return std::nullopt;
        }
        if (page->isEmpty())
        {
          sessionHasCompletionQueue = false;
          if (!nextPhase(SupersededSessionGcPhase::CandidateMembership))
          {
            database.rollback();
            return std::nullopt;
          }
          continue;
        }
        qint64 removed = 0;
        if (!deleteSupersededSessionNumericPage(
              database,
              QStringLiteral("scan_directory_completion_queue"),
              QStringLiteral("directory_id"),
              result.sessionId,
              *page,
              &removed,
              errorMessage))
        {
          database.rollback();
          return std::nullopt;
        }
        // Revisit the first remaining key: completion repair could insert
        // completion rows below a persisted numeric cursor between operations.
        cursor.numeric = 0;
        result.cursor = cursor.numeric;
        recordRemoval(removed);
        recordDirtyCursor(result.sessionId, cursor);
        break;
      }
      case SupersededSessionGcPhase::CandidateMembership:
      {
        if (cursor.blobCursor || cursor.numeric == 0)
        {
          const auto page = selectSupersededSessionMembershipPage(
            database,
            result.sessionId,
            cursor.blobCursor ? cursor.numeric : 0,
            cursor.blobCursor ? cursor.blob : QByteArray{},
            pageLimit,
            errorMessage);
          if (!page.has_value())
          {
            database.rollback();
            return std::nullopt;
          }
          if (!page->isEmpty())
          {
            qint64 removed = 0;
            if (!deleteSupersededSessionMembershipPage(
                  database, result.sessionId, *page, &removed, errorMessage))
            {
              database.rollback();
              return std::nullopt;
            }
            cursor.numeric = page->constLast().prefixId;
            cursor.blob = page->constLast().leafHash;
            cursor.blobCursor = true;
            result.cursor = cursor.numeric;
            recordRemoval(removed);
            recordDirtyCursor(result.sessionId, cursor);
            break;
          }
        }
        const qint64 afterPrefixId = cursor.blobCursor ? 0 : cursor.numeric;
        const auto prefixPage = selectSupersededSessionMembershipPrefixPage(
          database, result.sessionId, afterPrefixId, pageLimit, errorMessage);
        if (!prefixPage.has_value())
        {
          database.rollback();
          return std::nullopt;
        }
        if (!prefixPage->isEmpty())
        {
          qint64 removed = 0;
          if (!deleteSupersededSessionMembershipPrefixPage(
                database, result.sessionId, *prefixPage, &removed, errorMessage))
          {
            database.rollback();
            return std::nullopt;
          }
          cursor.numeric = prefixPage->constLast();
          cursor.blob.clear();
          cursor.blobCursor = false;
          result.cursor = cursor.numeric;
          recordRemoval(removed);
          recordDirtyCursor(result.sessionId, cursor);
          break;
        }
        if (!nextPhase(SupersededSessionGcPhase::ChangeQueue))
        {
          database.rollback();
          return std::nullopt;
        }
        continue;
      }
      case SupersededSessionGcPhase::FileSpool:
      {
        if (!spoolCountersSilenced)
        {
          bool spoolStateTableExists = false;
          if (!databaseTableExists(
                database, QStringLiteral("scan_discovery_spool_volume_count_state"),
                &spoolStateTableExists, errorMessage))
          {
            database.rollback();
            return std::nullopt;
          }
          if (spoolStateTableExists)
          {
            QSqlQuery silence(database);
            if (!silence.prepare(QStringLiteral(
                  "UPDATE scan_discovery_spool_volume_count_state SET initialized=0 "
                  "WHERE session_id=? AND initialized<>0")))
              return rollbackWith(silence.lastError().text());
            silence.bindValue(0, result.sessionId);
            if (!silence.exec())
              return rollbackWith(silence.lastError().text());
          }
          spoolCountersSilenced = true;
        }
        const auto page = selectBudgetedGcSpoolPage(
          database,
          result.sessionId,
          cursor.numeric,
          cursor.blobCursor,
          cursor.blob,
          remainingRows,
          (std::max)(qint64{0}, walCap - projectedWalBytes),
          *compactRowCharge,
          errorMessage);
        if (!page.has_value())
        {
          database.rollback();
          return std::nullopt;
        }
        result.rowsExamined += page->rowsExamined;
        remainingRows -= static_cast<int>(page->rowsExamined);
        result.reachedRowLimit = remainingRows <= 0;
        if (page->keys.isEmpty())
        {
          if (page->budgetExhausted)
          {
            result.blockedByWal = true;
            result.moreRemaining = true;
            return commitResult();
          }
          sessionHasSpool = false;
          if (!nextPhase(SupersededSessionGcPhase::DiscoveryFiles))
          {
            database.rollback();
            return std::nullopt;
          }
          continue;
        }
        qint64 removed = 0;
        if (!deleteBudgetedGcSpoolPage(
              database, result.sessionId, *page, &removed, errorMessage))
        {
          database.rollback();
          return std::nullopt;
        }
        const SpoolGcKey& lastKey = page->keys.constLast();
        cursor.numeric = lastKey.directoryId;
        cursor.blob.clear();
        cursor.blob.reserve(1 + lastKey.entryKey.size());
        cursor.blob.append(static_cast<char>(lastKey.entryKind & 0xff));
        cursor.blob.append(lastKey.entryKey);
        cursor.blobCursor = true;
        result.cursor = cursor.numeric;
        result.rowsRemoved += removed;
        result.compactRowsRemoved += page->compactRows;
        result.conservativeRowsRemoved += removed - page->compactRows;
        projectedWalBytes = saturatingAdd(projectedWalBytes, page->projectedWalBytes);
        recordDirtyCursor(result.sessionId, cursor);
        if (page->budgetExhausted)
        {
          result.blockedByWal = true;
          result.moreRemaining = true;
          return commitResult();
        }
        break;
      }
      case SupersededSessionGcPhase::DiscoveryFiles:
      {
        if (!sessionHasCloudWork.has_value())
        {
          sessionHasCloudWork = sessionHasRows(QStringLiteral("scan_discovery_cloud_work"));
          if (!sessionHasCloudWork.has_value())
          {
            database.rollback();
            return std::nullopt;
          }
        }
        const QString tableName = QStringLiteral("scan_discovery_files");
        const auto page = selectBudgetedGcFilePage(
          database, tableName, result.sessionId, 0, remainingRows,
          (std::max)(qint64{0}, walCap - projectedWalBytes), *compactRowCharge, errorMessage,
          *sessionHasCloudWork, true);
        if (!page.has_value())
        {
          database.rollback();
          return std::nullopt;
        }
        result.rowsExamined += page->rowsExamined;
        remainingRows -= static_cast<int>(page->rowsExamined);
        result.reachedRowLimit = remainingRows <= 0;
        if (page->ids.isEmpty())
        {
          if (page->budgetExhausted)
          {
            result.blockedByWal = true;
            result.moreRemaining = true;
            return commitResult();
          }
          sessionHasFiles = false;
          if (!nextPhase(SupersededSessionGcPhase::Directories))
          {
            database.rollback();
            return std::nullopt;
          }
          continue;
        }
        qint64 removed = 0;
        if (!deleteBudgetedGcFilePage(
              database, tableName, result.sessionId, *page, &removed, errorMessage))
        {
          database.rollback();
          return std::nullopt;
        }
        cursor.numeric = 0;
        cursor.blob.clear();
        cursor.blobCursor = false;
        result.cursor = 0;
        result.rowsRemoved += removed;
        result.compactRowsRemoved += page->compactRows;
        result.conservativeRowsRemoved += removed - page->compactRows;
        projectedWalBytes = saturatingAdd(projectedWalBytes, page->projectedWalBytes);
        recordDirtyCursor(result.sessionId, cursor);
        if (page->budgetExhausted)
        {
          result.blockedByWal = true;
          result.moreRemaining = true;
          return commitResult();
        }
        break;
      }
      case SupersededSessionGcPhase::ChangeQueue:
      {
        const auto page = selectSupersededSessionNumericPage(
          database, QStringLiteral("scan_change_queue"), QStringLiteral("id"),
          result.sessionId, 0, pageLimit, {}, false, errorMessage);
        if (!page.has_value())
        {
          database.rollback();
          return std::nullopt;
        }
        if (page->isEmpty())
        {
          if (!nextPhase(SupersededSessionGcPhase::FileSpool))
          {
            database.rollback();
            return std::nullopt;
          }
          continue;
        }
        qint64 removed = 0;
        if (!deleteSupersededSessionNumericPage(
              database, QStringLiteral("scan_change_queue"), QStringLiteral("id"),
              result.sessionId, *page, &removed, errorMessage))
        {
          database.rollback();
          return std::nullopt;
        }
        cursor.numeric = 0;
        result.cursor = 0;
        recordRemoval(removed);
        recordDirtyCursor(result.sessionId, cursor);
        break;
      }
      case SupersededSessionGcPhase::Directories:
      {
        // Numeric key is the last examined id, not merely the last deletion.
        // Blob records whether a complete sweep began at zero and made any
        // progress. A mid-sweep cursor without that marker needs one fresh sweep after wrap.
        const QByteArray noProgress = QByteArrayLiteral("directory-gc-v1:0");
        const QByteArray madeProgress = QByteArrayLiteral("directory-gc-v1:1");
        if (cursor.numeric == 0 && cursor.blob.isEmpty())
          cursor.blob = noProgress;
        const auto page = selectGcDirectoryCandidates(
          database, result.sessionId, cursor.numeric,
          std::min(pageLimit, kGcDirectorySubpageRows), errorMessage);
        if (!page.has_value())
        {
          database.rollback();
          return std::nullopt;
        }
        if (page->isEmpty())
        {
          QSqlQuery remaining(database);
          if (!remaining.prepare(QStringLiteral(
                "SELECT 1 FROM scan_discovery_dirs WHERE session_id=? LIMIT 1")))
            return rollbackWith(remaining.lastError().text());
          remaining.bindValue(0, result.sessionId);
          if (!remaining.exec())
            return rollbackWith(remaining.lastError().text());
          const bool dirsRemain = remaining.next();
          if (remaining.lastError().isValid())
            return rollbackWith(remaining.lastError().text());
          remaining.finish();
          if (!dirsRemain)
          {
            if (!nextPhase(SupersededSessionGcPhase::VolumeDeferrals))
            {
              database.rollback();
              return std::nullopt;
            }
            continue;
          }
          const bool blocked = cursor.blob == noProgress;
          cursor.numeric = 0;
          cursor.blob = noProgress;
          result.cursor = 0;
          clearDirtyCursor();
          if (!updateSupersededSessionGcCursor(
                database, result.sessionId, cursor.phase, 0, cursor.blob, errorMessage))
          {
            database.rollback();
            return std::nullopt;
          }
          if (blocked)
          {
            result.blockedByDependencies = true;
            sweep.sawBlockedByDependencies = true;
            sweep.afterSessionId = result.sessionId;
            result.auditMoreRemaining = eligibilityMore;
          }
          // Yield at every sweep boundary, including a marker-less cursor wrap.
          result.moreRemaining = true;
          remainingRows = 0;
          break;
        }
        if (!sessionHasFiles.has_value())
        {
          sessionHasFiles = sessionHasRows(QStringLiteral("scan_discovery_files"));
          if (!sessionHasFiles.has_value())
          {
            database.rollback();
            return std::nullopt;
          }
        }
        if (!sessionHasSpool.has_value())
        {
          sessionHasSpool = sessionHasRows(QStringLiteral("scan_discovery_file_spool"));
          if (!sessionHasSpool.has_value())
          {
            database.rollback();
            return std::nullopt;
          }
        }
        if (!sessionHasCompletionQueue.has_value())
        {
          sessionHasCompletionQueue =
            sessionHasRows(QStringLiteral("scan_directory_completion_queue"));
          if (!sessionHasCompletionQueue.has_value())
          {
            database.rollback();
            return std::nullopt;
          }
        }
        const auto removed = deleteGcDeletableDirectories(
          database, result.sessionId, *page, errorMessage, false, *sessionHasFiles,
          *sessionHasSpool, *sessionHasCompletionQueue);
        if (!removed.has_value())
        {
          database.rollback();
          return std::nullopt;
        }
        cursor.numeric = page->constLast();
        result.cursor = cursor.numeric;
        recordRemoval(*removed);
        const int held = static_cast<int>(page->size()) - static_cast<int>(*removed);
        result.rowsExamined += held;
        remainingRows -= std::min(held, remainingRows);
        if (*removed > 0)
          cursor.blob = madeProgress;
        recordDirtyCursor(result.sessionId, cursor);
        break;
      }
      case SupersededSessionGcPhase::VolumeDeferrals:
      case SupersededSessionGcPhase::VolumeAdmission:
      case SupersededSessionGcPhase::Volumes:
      {
        if (cursor.phase == SupersededSessionGcPhase::Volumes)
        {
          constexpr qint64 kJournalChildWalBytesPerRow = 1024 * 1024;
          const int childLimit = static_cast<int>(std::clamp<qint64>(
            (walCap - projectedWalBytes) / kJournalChildWalBytesPerRow, 0, remainingRows));
          bool childrenPresent = false;
          const auto removed = deleteGcJournalChildPage(
            database, result.sessionId, childLimit, &childrenPresent, errorMessage);
          if (!removed.has_value())
          {
            database.rollback();
            return std::nullopt;
          }
          if (childrenPresent)
          {
            recordRemoval(*removed, kJournalChildWalBytesPerRow);
            if (*removed == 0)
            {
              result.blockedByWal = true;
              result.moreRemaining = true;
              remainingRows = 0;
            }
            // Keep the existing phase/table marker until every child is gone.
            break;
          }
        }
        const QString tableName =
          cursor.phase == SupersededSessionGcPhase::VolumeDeferrals
            ? QStringLiteral("scan_discovery_volume_deferrals")
            : (cursor.phase == SupersededSessionGcPhase::VolumeAdmission
                 ? QStringLiteral("scan_discovery_volume_admission")
                 : QStringLiteral("scan_discovery_volumes"));
        const auto page = selectSupersededSessionVolumePage(
          database, tableName, result.sessionId, pageLimit, errorMessage);
        if (!page.has_value())
        {
          database.rollback();
          return std::nullopt;
        }
        const SupersededSessionGcPhase phase = cursor.phase;
        const SupersededSessionGcPhase following =
          phase == SupersededSessionGcPhase::VolumeDeferrals
            ? SupersededSessionGcPhase::VolumeAdmission
            : (phase == SupersededSessionGcPhase::VolumeAdmission
                 ? SupersededSessionGcPhase::Volumes
                 : SupersededSessionGcPhase::Scopes);
        if (page->isEmpty())
        {
          if (!nextPhase(following))
          {
            database.rollback();
            return std::nullopt;
          }
          continue;
        }
        qint64 removed = 0;
        if (!deleteSupersededSessionVolumePage(
              database, tableName, result.sessionId, *page, &removed, errorMessage))
        {
          database.rollback();
          return std::nullopt;
        }
        recordRemoval(removed);
        recordDirtyCursor(result.sessionId, cursor);
        break;
      }
      case SupersededSessionGcPhase::Scopes:
      {
        // A Scopes-phase cursor may have been selected before the bounded
        // operation-wide repair audit reaches it. Never finish over children.
        bool childrenPresent = false;
        if (!deleteGcJournalChildPage(database, result.sessionId, 0, &childrenPresent, errorMessage))
        {
          database.rollback();
          return std::nullopt;
        }
        if (childrenPresent)
        {
          if (!nextPhase(SupersededSessionGcPhase::Volumes))
          {
            database.rollback();
            return std::nullopt;
          }
          continue;
        }
        const auto page = selectSupersededSessionScopePage(
          database, result.sessionId, pageLimit, errorMessage);
        if (!page.has_value())
        {
          database.rollback();
          return std::nullopt;
        }
        if (page->isEmpty())
        {
          bool activeCounterRowsRemain = false;
          const auto activeCounterRowsRemoved = deleteSupersededSessionActiveCounterPage(
            database,
            result.sessionId,
            pageLimit,
            &activeCounterRowsRemain,
            errorMessage);
          if (!activeCounterRowsRemoved.has_value())
          {
            database.rollback();
            return std::nullopt;
          }
          recordRemoval(*activeCounterRowsRemoved);
          if (activeCounterRowsRemain)
          {
            // The existing Scopes phase has no key cursor, but the deletion
            // is idempotently ordered from the first remaining volume key.
            // Keep the phase durable and continue in the next bounded pass.
            result.moreRemaining = true;
            break;
          }
          if (!nextPhase(SupersededSessionGcPhase::Finished))
          {
            database.rollback();
            return std::nullopt;
          }
          ++result.sessionsCleared;
          continue;
        }
        qint64 removed = 0;
        if (!deleteSupersededSessionScopePage(
              database, result.sessionId, *page, &removed, errorMessage))
        {
          database.rollback();
          return std::nullopt;
        }
        recordRemoval(removed);
        recordDirtyCursor(result.sessionId, cursor);
        break;
      }
      case SupersededSessionGcPhase::Finished:
        break;
    }
  }
  if (cursor.phase == SupersededSessionGcPhase::Finished)
  {
    result.phase = static_cast<int>(cursor.phase);
    result.cursor = 0;
    result.moreRemaining = false;
    sweep.afterSessionId = result.sessionId;
  }

  if (!result.moreRemaining)
  {
    bool workRemains = eligibilityMore || sweep.sawBlockedByLease
                       || sweep.sawBlockedByUnresolvedIssues || sweep.sawBlockedByDependencies;
    if (continuation == nullptr && !supersededSessionGcWorkRemains(
          database, currentSessionId, &workRemains, errorMessage))
    {
      database.rollback();
      return std::nullopt;
    }
    result.moreRemaining = workRemains;
    result.auditMoreRemaining = eligibilityMore;
  }
  return commitResult();
}

std::optional<DiscoverySession> DurableScanState::sessionById(
  const QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The durable session identifier is invalid."), errorMessage);
    return std::nullopt;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT id, configuration_digest, generation, state, coverage_state, media_mode, "
        "authorization_epoch, discovered_candidates, candidate_plan_state, "
        "candidate_count_valid, unique_checked_count, "
        "unique_checked_count_valid FROM scan_discovery_sessions "
        "WHERE id = ? AND state <> 6")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return readSession(query);
}

std::optional<DiscoveryProgress> DurableScanState::closeCandidatePlanIfDiscoverySettled(
  QSqlDatabase& database,
  const qint64 sessionId,
  QString* errorMessage,
  const bool revalidatedFallbackTraversalBarrier,
  const DiscoveryCandidatePlanIdentity* expectedIdentity)
{
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The candidate-plan session identifier is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto failPlan = [&](const QString& message) -> std::optional<DiscoveryProgress> {
    database.rollback();
    fail(message, errorMessage);
    return std::nullopt;
  };

  QSqlQuery session(database);
  if (!session.prepare(QStringLiteral(
        "SELECT discovered_candidates,candidate_plan_state,candidate_count_valid,state, "
        "generation,authorization_epoch,configuration_digest,"
        "unique_checked_count,unique_checked_count_valid "
        "FROM scan_discovery_sessions WHERE id=? AND state<>6")))
  {
    return failPlan(session.lastError().text());
  }
  session.bindValue(0, sessionId);
  if (!session.exec() || !session.next())
  {
    return failPlan(
      session.lastError().text().isEmpty()
        ? QStringLiteral("The candidate-plan discovery session was not found.")
        : session.lastError().text());
  }
  qint64 discoveredCandidates = qMax<qint64>(0, session.value(0).toLongLong());
  DiscoveryCandidatePlanState planState = static_cast<DiscoveryCandidatePlanState>(
    qBound(0, session.value(1).toInt(), 2));
  bool countValid = session.value(2).toBool();
  const int sessionState = session.value(3).toInt();
  const int generation = session.value(4).toInt();
  const quint64 authorizationEpoch = session.value(5).toULongLong();
  const QByteArray configurationDigest = session.value(6).toByteArray();
  const qint64 uniqueCheckedCount = qMax<qint64>(0, session.value(7).toLongLong());
  const bool uniqueCheckedCountValid = session.value(8).toBool();
  session.finish();

  // Check the caller's plan identity before the idempotent Closed fast path
  // as well as before any mutation. A delayed closure from an earlier
  // authorization/configuration generation must not manufacture an exact
  // result from a row that has since been repurposed. This is an optimistic
  // concurrency check, not a SQL error: roll back and explicitly distinguish
  // this stale response from an ordinary open/non-authoritative snapshot.
  if (
    expectedIdentity != nullptr
    && (expectedIdentity->generation != generation
        || expectedIdentity->authorizationEpoch != authorizationEpoch
        || expectedIdentity->configurationDigest != configurationDigest))
  {
    database.rollback();
    DiscoveryProgress stale;
    stale.candidatePlanIdentityStale = true;
    return stale;
  }

  if (planState == DiscoveryCandidatePlanState::Closed && countValid)
  {
    if (!database.commit())
    {
      return failPlan(database.lastError().text());
    }
    DiscoveryProgress snapshot;
    snapshot.discoveredCandidates = discoveredCandidates;
    snapshot.candidatePlanState = planState;
    snapshot.candidateCountValid = true;
    snapshot.discoveredCandidatesExact = true;
    snapshot.uniqueCheckedCount = uniqueCheckedCount;
    snapshot.uniqueCheckedCountValid = uniqueCheckedCountValid;
    snapshot.coverage = DiscoveryCoverageState::Complete;
    return snapshot;
  }

  // An invalidated session that is already normalized to Partial with an
  // invalid zero checked count can never close in this plan generation.
  // Return immediately without running the discovery fence probes or writing
  // a redundant row update on every poll.
  if (
    !countValid && planState == DiscoveryCandidatePlanState::Partial
    && uniqueCheckedCount == 0 && !uniqueCheckedCountValid)
  {
    if (!database.commit())
    {
      return failPlan(database.lastError().text());
    }
    DiscoveryProgress snapshot;
    snapshot.discoveredCandidates = discoveredCandidates;
    snapshot.candidatePlanState = DiscoveryCandidatePlanState::Partial;
    snapshot.candidateCountValid = false;
    snapshot.discoveredCandidatesExact = false;
    snapshot.uniqueCheckedCount = 0;
    snapshot.uniqueCheckedCountValid = false;
    snapshot.coverage = DiscoveryCoverageState::Partial;
    return snapshot;
  }

  // This is the discovery-side closure fence. Pending active/spooled file
  // rows are deliberately omitted: they are already members of the plan and
  // can continue through validation while the exact target is displayed.
  QSqlQuery fence(database);
  if (!fence.prepare(QStringLiteral(
        // Materialized witnesses are small (one row per journal volume), so
        // materialize the immutable ready set once and let both the pending
        // queue and volume fences reuse it.  The two queue probes below are
        // bounded range EXISTS statements over the pending queue index; they
        // never scan the already-owned interval.
        "WITH ready_journal AS ("
        "SELECT witness.session_id,witness.volume_key,witness.initial_cursor_usn,"
        "witness.fixed_fence_usn "
        "FROM scan_discovery_journal_materialization_witness AS witness "
        "JOIN scan_discovery_volumes AS volume "
        "ON volume.session_id=witness.session_id AND volume.volume_key=witness.volume_key "
        "AND witness.volume_serial=volume.volume_serial "
        "AND witness.journal_id=volume.journal_id "
        "AND volume.journal_supported=1 "
        "WHERE witness.generation=? AND witness.authorization_epoch=? "
        "AND witness.configuration_digest=? "
        "AND witness.initial_cursor_usn>=0 AND witness.all_obligations_owned=1 "
        "AND witness.materialized_cursor_usn=witness.fixed_fence_usn) "
        "SELECT "
        // Only enabled included scopes are discovery producers.  A session
        // can retain a disabled or exclusion-only frontier row after
        // configuration reconciliation; those rows have no producer
        // that can ever settle them and must not hold the candidate-plan
        // closure fence open.  Match the volume as well because scope
        // ordinals are scoped by kind and may be shared with an excluded
        // root.
        "EXISTS(SELECT 1 FROM scan_discovery_dirs AS directory "
        "JOIN scan_discovery_scopes AS scope "
        "ON scope.session_id=directory.session_id "
        "AND scope.ordinal=directory.scope_ordinal "
        "AND scope.volume_key=directory.volume_key "
        "AND scope.scope_kind=0 AND scope.enabled=1 "
        "WHERE directory.session_id=? "
        "AND (directory.state IN (0,1) OR directory.error<>'')),"
        // Journal changes are keyed by volume rather than scope.  They are
        // relevant only when that volume still has an enabled included scope;
        // an orphaned/exclusion-only queue must not block exact closure.
        "EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume "
        "LEFT JOIN ready_journal AS ready "
        "ON ready.session_id=volume.session_id AND ready.volume_key=volume.volume_key "
        "WHERE volume.session_id=? AND EXISTS("
        "SELECT 1 FROM scan_discovery_scopes AS scope "
        "WHERE scope.session_id=volume.session_id AND scope.volume_key=volume.volume_key "
        "AND scope.scope_kind=0 AND scope.enabled=1) "
        // A ready witness owns the queue interval it has durably resolved.
        // Rows before its initial cursor or at/after its fixed fence remain
        // outside the proof and are each tested through the covering pending
        // index.  Without a ready witness, any pending row is still a fence.
        "AND ((ready.session_id IS NULL AND EXISTS("
        "SELECT 1 FROM scan_change_queue AS change "
        "INDEXED BY idx_scan_change_queue_pending "
        "WHERE change.session_id=volume.session_id AND change.volume_key=volume.volume_key "
        "AND change.state=0)) OR (ready.session_id IS NOT NULL AND (EXISTS("
        "SELECT 1 FROM scan_change_queue AS before_change "
        "INDEXED BY idx_scan_change_queue_pending "
        "WHERE before_change.session_id=volume.session_id "
        "AND before_change.volume_key=volume.volume_key AND before_change.state=0 "
        "AND before_change.usn<ready.initial_cursor_usn) OR EXISTS("
        "SELECT 1 FROM scan_change_queue AS after_change "
        "INDEXED BY idx_scan_change_queue_pending "
        "WHERE after_change.session_id=volume.session_id "
        "AND after_change.volume_key=volume.volume_key AND after_change.state=0 "
        "AND after_change.usn>=ready.fixed_fence_usn))))),"
        // A discovery volume is meaningful only when it has an enabled
        // included scope. A volume reached solely through an excluded root
        // has no producer/frontier and must not hold the candidate-plan
        // fence open forever.
        "EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume "
        "WHERE volume.session_id=? AND volume.error<>'' AND EXISTS("
        "SELECT 1 FROM scan_discovery_scopes AS scope "
        "WHERE scope.session_id=volume.session_id AND scope.volume_key=volume.volume_key "
        "AND scope.scope_kind=0 AND scope.enabled=1)),"
        "EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume "
        "LEFT JOIN ready_journal AS ready "
        "ON ready.session_id=volume.session_id AND ready.volume_key=volume.volume_key "
        "WHERE volume.session_id=? "
        "AND volume.journal_supported=1 AND EXISTS(SELECT 1 FROM scan_discovery_scopes AS scope "
        "WHERE scope.session_id=volume.session_id AND scope.volume_key=volume.volume_key "
        "AND scope.scope_kind=0 AND scope.enabled=1) "
        "AND (volume.state IN (0,1) OR volume.fence_usn=0 OR volume.cursor_usn<>volume.fence_usn) "
        // A fully materialized witness is a stronger, immutable closure
        // proof than the mutable applied-cursor state.  It permits the
        // validation lane to remain active while discovery is closed.
        "AND ready.session_id IS NULL),"
        "EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume WHERE volume.session_id=? "
        "AND volume.journal_supported=0 AND volume.state IN (0,1) AND EXISTS("
        "SELECT 1 FROM scan_discovery_scopes AS scope "
        "WHERE scope.session_id=volume.session_id AND scope.volume_key=volume.volume_key "
        "AND scope.scope_kind=0 AND scope.enabled=1)),"
         "EXISTS(SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
         "WHERE deferred.session_id=? AND deferred.is_deferred=1 AND EXISTS("
         "SELECT 1 FROM scan_discovery_scopes AS scope "
         "WHERE scope.session_id=deferred.session_id AND scope.volume_key=deferred.volume_key "
         "AND scope.scope_kind=0 AND scope.enabled=1))")))
  {
    return failPlan(fence.lastError().text());
  }
  fence.bindValue(0, generation); // ready-witness generation
  fence.bindValue(1, authorizationEpoch); // ready-witness authorization
  fence.bindValue(2, configurationDigest); // ready-witness digest
  fence.bindValue(3, sessionId); // settled directory frontier
  fence.bindValue(4, sessionId); // pending changes and ready volumes
  fence.bindValue(5, sessionId); // volume errors
  fence.bindValue(6, sessionId); // journal volumes
  fence.bindValue(7, sessionId); // non-journal volumes
  fence.bindValue(8, sessionId); // deferrals
  if (!fence.exec() || !fence.next())
  {
    return failPlan(
      fence.lastError().text().isEmpty()
        ? QStringLiteral("The candidate-plan discovery fence could not be read.")
        : fence.lastError().text());
  }
  const bool frontierPending = fence.value(0).toBool();
  const bool changesPending = fence.value(1).toBool();
  const bool volumeError = fence.value(2).toBool();
  const bool journalVolumesPending = fence.value(3).toBool();
  const bool nonJournalVolumesPending = fence.value(4).toBool();
  const bool deferred = fence.value(5).toBool();
  fence.finish();

  // A non-journal volume normally stays Active until its final consistency
  // traversal reaches the terminal publication boundary. Once every
  // directory producer has settled, that Active flag is no longer an open
  // discovery source: all candidate keys are durably present in the
  // membership ledger and file validation may continue against the closed
  // plan. The explicit barrier argument is supplied only after the caller has
  // joined traversal and revalidated the included roots; that proof is also
  // valid for a newly-created baseline whose session state has not yet been
  // advanced to FallbackTraversal. Do not require the historical session
  // label here: doing so leaves the exact plan open until a later validation
  // boundary even though discovery has already closed.
  // Journal-backed volumes keep their stronger cursor/fence proof in every
  // phase.
  const bool finalNonJournalTraversalSettled =
    revalidatedFallbackTraversalBarrier
    && !frontierPending;
  const bool volumesPending = volumeError || journalVolumesPending
                              || (nonJournalVolumesPending
                                  && !finalNonJournalTraversalSettled);
  const bool sessionNeedsRecovery =
    sessionState == static_cast<int>(DiscoverySessionState::Failed);
  if (
    sessionNeedsRecovery || frontierPending || changesPending || volumesPending || deferred)
  {
    // The plan remains open, but when the only unsettled producers are
    // already-enumerated directories awaiting their automatic traversal
    // retry, nearly every member is already counted. Report that as a
    // provisional total so progress can show an approximate remainder
    // instead of waiting for the retry to reach the end of the queue.
    bool provisional = false;
    if (countValid && frontierPending && !sessionNeedsRecovery && !changesPending
        && !volumeError && !journalVolumesPending && !deferred
        && (!nonJournalVolumesPending || revalidatedFallbackTraversalBarrier))
    {
      QSqlQuery otherFrontier(database);
      if (!otherFrontier.prepare(QStringLiteral(
            "SELECT EXISTS(SELECT 1 FROM scan_discovery_dirs AS directory "
            "JOIN scan_discovery_scopes AS scope "
            "ON scope.session_id=directory.session_id "
            "AND scope.ordinal=directory.scope_ordinal "
            "AND scope.volume_key=directory.volume_key "
            "AND scope.scope_kind=0 AND scope.enabled=1 "
            "WHERE directory.session_id=? "
            "AND (directory.state IN (0,1) OR (directory.error<>'' "
            "AND NOT (directory.state=2 AND directory.error=?))))")))
      {
        return failPlan(otherFrontier.lastError().text());
      }
      otherFrontier.bindValue(0, sessionId);
      otherFrontier.bindValue(1, directoryTraversalRetryPendingMarker());
      if (!otherFrontier.exec() || !otherFrontier.next())
      {
        return failPlan(
          otherFrontier.lastError().text().isEmpty()
            ? QStringLiteral("The candidate-plan retry frontier could not be read.")
            : otherFrontier.lastError().text());
      }
      provisional = !otherFrontier.value(0).toBool();
      otherFrontier.finish();
    }
    planState = deferred ? DiscoveryCandidatePlanState::Partial : DiscoveryCandidatePlanState::Open;
    QSqlQuery mark(database);
    if (!mark.prepare(QStringLiteral(
          "UPDATE scan_discovery_sessions SET candidate_plan_state=?, updated_ms=? "
          "WHERE id=? AND state<>6")))
    {
      return failPlan(mark.lastError().text());
    }
    mark.bindValue(0, static_cast<int>(planState));
    mark.bindValue(1, nowMs());
    mark.bindValue(2, sessionId);
    if (!mark.exec() || mark.numRowsAffected() != 1)
    {
      return failPlan(
        mark.lastError().text().isEmpty()
          ? QStringLiteral("The candidate-plan discovery session disappeared.")
          : mark.lastError().text());
    }
    if (!database.commit())
    {
      return failPlan(database.lastError().text());
    }
    DiscoveryProgress snapshot;
    snapshot.discoveredCandidates = discoveredCandidates;
    snapshot.candidatePlanState = planState;
    snapshot.candidateCountValid = countValid;
    snapshot.discoveredCandidatesExact = false;
    snapshot.candidatePlanProvisional = provisional;
    snapshot.uniqueCheckedCount = uniqueCheckedCount;
    snapshot.uniqueCheckedCountValid = uniqueCheckedCountValid;
    snapshot.coverage = DiscoveryCoverageState::Partial;
    return snapshot;
  }

  // An explicitly invalidated session has no proof that candidates
  // which were already promoted and pruned are represented by the ledger.
  // Never reconstruct an exact total from the remaining frontier: doing so
  // could undercount a real plan (or retain a deleted path). Such a session
  // stays resumable/partial until a fresh baseline establishes membership.
  // It can never close in this plan generation, so return before the
  // completed-file COUNT below: every waiting validator polls this function
  // and the COUNT made each poll scan all finished rows of the session.
  // shortcut: the stored lower bound is no longer raised to the finished-row
  // count on this path (completeSession still does it once), upgrade when
  // progress needs a tighter running lower bound for an invalid plan.
  if (!countValid)
  {
    if (
      planState != DiscoveryCandidatePlanState::Partial || uniqueCheckedCount != 0
      || uniqueCheckedCountValid)
    {
      QSqlQuery mark(database);
      if (!mark.prepare(QStringLiteral(
            "UPDATE scan_discovery_sessions SET candidate_plan_state=2, "
            "candidate_count_valid=0, unique_checked_count=0, "
            "unique_checked_count_valid=0, updated_ms=? WHERE id=? AND state<>6")))
      {
        return failPlan(mark.lastError().text());
      }
      mark.bindValue(0, nowMs());
      mark.bindValue(1, sessionId);
      if (!mark.exec() || mark.numRowsAffected() != 1)
      {
        return failPlan(
          mark.lastError().text().isEmpty()
            ? QStringLiteral("The invalid candidate-plan session disappeared.")
            : mark.lastError().text());
      }
    }
    if (!database.commit())
    {
      return failPlan(database.lastError().text());
    }
    DiscoveryProgress snapshot;
    snapshot.discoveredCandidates = discoveredCandidates;
    snapshot.candidatePlanState = DiscoveryCandidatePlanState::Partial;
    snapshot.candidateCountValid = false;
    snapshot.discoveredCandidatesExact = false;
    snapshot.uniqueCheckedCount = 0;
    snapshot.uniqueCheckedCountValid = false;
    snapshot.coverage = DiscoveryCoverageState::Partial;
    return snapshot;
  }

  // The membership counter is maintained transactionally at every
  // discovery/journal boundary.  The completed-file count below is only a
  // lower-bound repair for an inconsistent session, so it must run
  // after the discovery fence has settled.  Running it before the fence made
  // every polling call scan all completed rows while enumeration was still
  // producing candidates.  Scope the repair through the enabled included
  // scope contract: retained directories from an older generation can still
  // contain valid candidates after an unaffected-scope recovery, while
  // disabled and exclusion-only frontier rows must never inflate this plan.
  qint64 completedCandidateLowerBound = 0;
  QElapsedTimer completedCandidateTimer;
  completedCandidateTimer.start();
  QSqlQuery completedCandidates(database);
  if (!completedCandidates.prepare(QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files AS file "
        "JOIN scan_discovery_dirs AS directory "
        "ON directory.id=file.directory_id "
        "AND directory.session_id=file.session_id "
        "JOIN scan_discovery_scopes AS scope "
        "ON scope.session_id=directory.session_id "
        "AND scope.scope_kind=0 AND scope.enabled=1 "
        "AND scope.ordinal=directory.scope_ordinal "
        "AND scope.volume_key=directory.volume_key "
        "WHERE file.session_id=? AND file.state IN (2,3)")))
  {
    return failPlan(completedCandidates.lastError().text());
  }
  completedCandidates.bindValue(0, sessionId);
  if (!completedCandidates.exec())
  {
    return failPlan(completedCandidates.lastError().text());
  }
  while (completedCandidates.next())
  {
    const qint64 completed = qMax<qint64>(0, completedCandidates.value(0).toLongLong());
    completedCandidateLowerBound =
      completed > std::numeric_limits<qint64>::max() - completedCandidateLowerBound
        ? std::numeric_limits<qint64>::max()
        : completedCandidateLowerBound + completed;
  }
  if (completedCandidates.lastError().isValid())
  {
    return failPlan(completedCandidates.lastError().text());
  }
  completedCandidates.finish();
  qCInfo(durableScanStateLog).noquote()
    << QStringLiteral(
         "{\"event\":\"candidate_plan_completed_lower_bound\","
         "\"session_id\":%1,\"completed_rows\":%2,\"duration_ns\":%3}")
         .arg(sessionId)
         .arg(completedCandidateLowerBound)
         .arg(completedCandidateTimer.nsecsElapsed());
  if (completedCandidateLowerBound > discoveredCandidates)
  {
    discoveredCandidates = completedCandidateLowerBound;
    QSqlQuery retainCompletedLowerBound(database);
    if (!retainCompletedLowerBound.prepare(QStringLiteral(
          "UPDATE scan_discovery_sessions SET discovered_candidates=?, updated_ms=? "
          "WHERE id=? AND state<>6")))
    {
      return failPlan(retainCompletedLowerBound.lastError().text());
    }
    retainCompletedLowerBound.bindValue(0, discoveredCandidates);
    retainCompletedLowerBound.bindValue(1, nowMs());
    retainCompletedLowerBound.bindValue(2, sessionId);
    if (!retainCompletedLowerBound.exec() || retainCompletedLowerBound.numRowsAffected() != 1)
    {
      return failPlan(
        retainCompletedLowerBound.lastError().text().isEmpty()
          ? QStringLiteral("The candidate-plan completed lower bound could not be retained.")
          : retainCompletedLowerBound.lastError().text());
    }
  }

  // No producers remain and the durable membership counter is valid.  The
  // final repair above is intentionally paid only at this exact-plan
  // boundary; subsequent calls take the Closed fast path at the top.

  QSqlQuery close(database);
  if (!close.prepare(QStringLiteral(
        "UPDATE scan_discovery_sessions SET discovered_candidates=?, "
        "candidate_plan_state=1, candidate_count_valid=1, updated_ms=? "
        "WHERE id=? AND state<>6")))
  {
    return failPlan(close.lastError().text());
  }
  close.bindValue(0, discoveredCandidates);
  close.bindValue(1, nowMs());
  close.bindValue(2, sessionId);
  if (!close.exec() || close.numRowsAffected() != 1)
  {
    return failPlan(
      close.lastError().text().isEmpty()
        ? QStringLiteral("The candidate-plan discovery session disappeared while closing.")
        : close.lastError().text());
  }
  if (!database.commit())
  {
    return failPlan(database.lastError().text());
  }
  DiscoveryProgress snapshot;
  snapshot.discoveredCandidates = discoveredCandidates;
  snapshot.candidatePlanState = DiscoveryCandidatePlanState::Closed;
  snapshot.candidateCountValid = true;
  snapshot.discoveredCandidatesExact = true;
  snapshot.uniqueCheckedCount = uniqueCheckedCount;
  snapshot.uniqueCheckedCountValid = uniqueCheckedCountValid;
  snapshot.coverage = DiscoveryCoverageState::Complete;
  return snapshot;
}

QByteArray DurableScanState::configurationDigest(
  const MediaMode mediaMode, const QVector<DiscoveryScopeSeed>& scopes)
{
  QCryptographicHash hash(QCryptographicHash::Sha256);
  hash.addData(QByteArray::number(static_cast<int>(mediaMode)));
  const std::string_view policyTag = dedup::intrinsicPathPolicyVersionTag();
  hash.addData(QByteArrayLiteral("intrinsic-policy="));
  hash.addData(QByteArray(policyTag.data(), static_cast<qsizetype>(policyTag.size())));
  hash.addData(QByteArrayLiteral("\0"));
  hash.addData(dedup::intrinsicPathPolicyCompatibilityIdentity());
  hash.addData(QByteArrayLiteral("\0"));
  for (const DiscoveryScopeSeed& scope : scopes)
  {
    hash.addData(QByteArray(1, scope.scopeKind == 0 ? '\0' : '\1'));
    hash.addData(scope.pathKey);
    hash.addData(scope.rootVolumeSerial);
    hash.addData(scope.rootFileId);
    if (scope.locatorOnly)
    {
      hash.addData(QByteArrayLiteral("locator-only-exclusion-v1"));
    }
  }
  return hash.result();
}

std::optional<DiscoveryConfigurationStatus> DurableScanState::classifyConfiguration(
  const QSqlDatabase& database,
  const DiscoverySessionSeed& desired,
  QString* errorMessage)
{
  if (
    desired.configurationDigest.size() != 32
    || desired.configurationDigest != configurationDigest(desired.mediaMode, desired.scopes))
  {
    fail(QStringLiteral("The discovery configuration digest is invalid."), errorMessage);
    return std::nullopt;
  }

  QString queryError;
  if (const auto exact =
        findCompatibleSession(database, desired.configurationDigest, &queryError))
  {
    DiscoveryConfigurationStatus status;
    status.session = exact;
    if (exact->state == DiscoverySessionState::FallbackTraversal)
    {
      status.compatibility = DiscoveryConfigurationCompatibility::RestartAffected;
    }
    else if (
      exact->state == DiscoverySessionState::Complete
      && exact->coverage == DiscoveryCoverageState::Complete)
    {
      status.compatibility = DiscoveryConfigurationCompatibility::CompleteCompatible;
    }
    else
    {
      status.compatibility = DiscoveryConfigurationCompatibility::ResumeCompatible;
    }
    return status;
  }
  if (!queryError.isEmpty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = queryError;
    }
    return std::nullopt;
  }

  const auto latest = latestSession(database, &queryError);
  if (!latest)
  {
    if (!queryError.isEmpty())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = queryError;
      }
      return std::nullopt;
    }
    return DiscoveryConfigurationStatus{};
  }

  DiscoveryConfigurationStatus status;
  status.session = latest;
  status.compatibility = DiscoveryConfigurationCompatibility::RestartAffected;
  if (latest->mediaMode != desired.mediaMode)
  {
    return status;
  }

  struct ScopeIdentity
  {
    int ordinal = 0;
    QByteArray volumeSerial;
    QByteArray fileId;
    bool locatorOnly = false;
  };
  QHash<QByteArray, ScopeIdentity> existingIncluded;
  QHash<QByteArray, ScopeIdentity> existingExcluded;
  QSqlQuery scopes(database);
  scopes.prepare(QStringLiteral(
    "SELECT scope_kind, ordinal, path_key, root_volume_serial, root_file_id "
    "FROM scan_discovery_scopes WHERE session_id = ? AND enabled = 1"));
  scopes.bindValue(0, latest->id);
  if (!scopes.exec())
  {
    fail(scopes, errorMessage);
    return std::nullopt;
  }
  while (scopes.next())
  {
    ScopeIdentity identity{
      .ordinal = scopes.value(1).toInt(),
      .volumeSerial = scopes.value(3).toByteArray(),
      .fileId = scopes.value(4).toByteArray(),
    };
    identity.locatorOnly =
      hasLocatorOnlyIdentity(scopes.value(0).toInt(), identity.volumeSerial, identity.fileId);
    (scopes.value(0).toInt() == 0 ? existingIncluded : existingExcluded)
      .insert(scopes.value(2).toByteArray(), std::move(identity));
  }
  if (scopes.lastError().isValid())
  {
    fail(scopes, errorMessage);
    return std::nullopt;
  }

  QHash<QByteArray, DiscoveryScopeSeed> desiredIncluded;
  QHash<QByteArray, DiscoveryScopeSeed> desiredExcluded;
  for (const DiscoveryScopeSeed& scope : desired.scopes)
  {
    if (
      !scope.enabled || scope.pathKey.isEmpty() || !validScopeSeedIdentity(scope))
    {
      fail(QStringLiteral("The desired discovery scope is invalid."), errorMessage);
      return std::nullopt;
    }
    QHash<QByteArray, DiscoveryScopeSeed>& destination =
      scope.scopeKind == 0 ? desiredIncluded : desiredExcluded;
    if (destination.contains(scope.pathKey))
    {
      fail(QStringLiteral("The desired discovery configuration contains a duplicate scope."),
           errorMessage);
      return std::nullopt;
    }
    destination.insert(scope.pathKey, scope);
  }

  // Locator-only exclusions deliberately have no physical target identity.
  // Exact digests resume normally above; any other transition involving one
  // is classified as an affected restart.  reconcileIncludedScopes keeps the
  // session for a pure exclusion add and replaces it for everything else.
  if (
    std::ranges::any_of(
      desiredExcluded, [](const DiscoveryScopeSeed& scope) { return scope.locatorOnly; })
    || std::ranges::any_of(
      existingExcluded, [](const ScopeIdentity& scope) { return scope.locatorOnly; }))
  {
    return status;
  }

  if (existingExcluded.size() != desiredExcluded.size())
  {
    return status;
  }
  for (auto cursor = desiredExcluded.cbegin(); cursor != desiredExcluded.cend(); ++cursor)
  {
    const auto existing = existingExcluded.constFind(cursor.key());
    if (
      existing == existingExcluded.cend() || existing->ordinal != cursor->ordinal
      || existing->volumeSerial != cursor->rootVolumeSerial
      || existing->fileId != cursor->rootFileId)
    {
      return status;
    }
  }

  bool includedWorkChanged = existingIncluded.size() != desiredIncluded.size();
  for (auto cursor = desiredIncluded.cbegin(); cursor != desiredIncluded.cend(); ++cursor)
  {
    const auto existing = existingIncluded.constFind(cursor.key());
    if (existing == existingIncluded.cend())
    {
      includedWorkChanged = true;
      continue;
    }
    if (
      existing->volumeSerial != cursor->rootVolumeSerial
      || existing->fileId != cursor->rootFileId)
    {
      return status;
    }
    includedWorkChanged = includedWorkChanged || existing->ordinal != cursor->ordinal;
  }

  if (includedWorkChanged)
  {
    status.compatibility = DiscoveryConfigurationCompatibility::ResumeCompatible;
  }
  else if (
    latest->state == DiscoverySessionState::Complete
    && latest->coverage == DiscoveryCoverageState::Complete)
  {
    status.compatibility = DiscoveryConfigurationCompatibility::CompleteCompatible;
  }
  else
  {
    status.compatibility = DiscoveryConfigurationCompatibility::ResumeCompatible;
  }
  return status;
}

std::optional<DiscoverySession> DurableScanState::reconcileIncludedScopes(
  QSqlDatabase& database,
  const DiscoverySessionSeed& seed,
  bool* handled,
  bool* changed,
  QString* errorMessage,
  const std::function<bool()>& cancelled,
  const int retirePageRows)
{
  if (handled != nullptr)
  {
    *handled = false;
  }
  if (changed != nullptr)
  {
    *changed = false;
  }
  if (seed.configurationDigest.size() != 32)
  {
    fail(QStringLiteral("The discovery configuration digest is invalid."), errorMessage);
    return std::nullopt;
  }

  QString latestError;
  const std::optional<DiscoverySession> latest = latestSession(database, &latestError);
  if (!latest)
  {
    if (!latestError.isEmpty() && errorMessage != nullptr)
    {
      *errorMessage = latestError;
    }
    return std::nullopt;
  }
  if (latest->mediaMode != seed.mediaMode)
  {
    return std::nullopt;
  }

  struct ExistingScope
  {
    int ordinal = 0;
    QString locator;
    QByteArray pathKey;
    QByteArray rootVolumeSerial;
    QByteArray rootFileId;
    QByteArray volumeKey;
    bool locatorOnly = false;
  };
  QHash<QByteArray, ExistingScope> existingIncluded;
  QHash<QByteArray, ExistingScope> existingExcluded;
  QSqlQuery readScopes(database);
  readScopes.prepare(QStringLiteral(
    "SELECT scope_kind, ordinal, locator, path_key, root_volume_serial, root_file_id, "
    "volume_key FROM scan_discovery_scopes WHERE session_id = ? AND enabled = 1 "
    "ORDER BY scope_kind, ordinal"));
  readScopes.bindValue(0, latest->id);
  if (!readScopes.exec())
  {
    fail(readScopes, errorMessage);
    return std::nullopt;
  }
  while (readScopes.next())
  {
    ExistingScope scope{
      .ordinal = readScopes.value(1).toInt(),
      .locator = readScopes.value(2).toString(),
      .pathKey = readScopes.value(3).toByteArray(),
      .rootVolumeSerial = readScopes.value(4).toByteArray(),
      .rootFileId = readScopes.value(5).toByteArray(),
      .volumeKey = readScopes.value(6).toByteArray(),
    };
    scope.locatorOnly = hasLocatorOnlyIdentity(
      readScopes.value(0).toInt(), scope.rootVolumeSerial, scope.rootFileId);
    const QByteArray scopeKey = scope.pathKey;
    (readScopes.value(0).toInt() == 0 ? existingIncluded : existingExcluded)
      .insert(scopeKey, std::move(scope));
  }
  if (readScopes.lastError().isValid())
  {
    fail(readScopes, errorMessage);
    return std::nullopt;
  }

  QHash<QByteArray, DiscoveryScopeSeed> desiredIncluded;
  QHash<QByteArray, DiscoveryScopeSeed> desiredExcluded;
  for (const DiscoveryScopeSeed& scope : seed.scopes)
  {
    if (
      scope.pathKey.isEmpty() || !validScopeSeedIdentity(scope) || scope.volumeKey.isEmpty()
      || scope.ordinal < 0 || scope.scopeKind < 0 || scope.scopeKind > 1 || !scope.enabled)
    {
      fail(QStringLiteral("The desired discovery scope is invalid."), errorMessage);
      return std::nullopt;
    }
    QHash<QByteArray, DiscoveryScopeSeed>& destination =
      scope.scopeKind == 0 ? desiredIncluded : desiredExcluded;
    if (destination.contains(scope.pathKey))
    {
      fail(QStringLiteral("The desired discovery configuration contains a duplicate scope."),
           errorMessage);
      return std::nullopt;
    }
    destination.insert(scope.pathKey, scope);
  }

  if (
    std::ranges::any_of(
      desiredExcluded, [](const DiscoveryScopeSeed& scope) { return scope.locatorOnly; })
    || std::ranges::any_of(
      existingExcluded, [](const ExistingScope& scope) { return scope.locatorOnly; }))
  {
    // No directory job is ever seeded from a locator-only sentinel.  Only an
    // exclusion add (optionally swallowing narrower child exclusions) on an
    // unfinished non-journal session is reconciled in place: the add branch
    // below is path-based and seeds nothing.  Everything else keeps
    // whole-session replacement as the conservative fallback.
    // shortcut: journal-backed sessions keep replacement, upgrade with plan E40.
    QSqlQuery journalBacked(database);
    journalBacked.prepare(QStringLiteral(
      "SELECT EXISTS(SELECT 1 FROM scan_discovery_volumes "
      "WHERE session_id = ? AND journal_supported = 1)"));
    journalBacked.bindValue(0, latest->id);
    if (!journalBacked.exec() || !journalBacked.next())
    {
      fail(journalBacked, errorMessage);
      return std::nullopt;
    }
    // shortcut: an exclusion on a finished drive starts a new baseline, as
    // before; upgrade when the stage merge filters exclusions case-blind.
    // A root without a volume row is not finished.
    QSet<QByteArray> finishedRootKeys;
    QSqlQuery finishedRoots(database);
    finishedRoots.prepare(QStringLiteral(
      "SELECT scope.path_key FROM scan_discovery_scopes AS scope "
      "JOIN scan_discovery_volumes AS volume ON volume.session_id = scope.session_id "
      "AND volume.volume_key = scope.volume_key "
      "WHERE scope.session_id = ? AND scope.scope_kind = 0 AND scope.enabled = 1 "
      "AND volume.state = 3"));
    finishedRoots.bindValue(0, latest->id);
    if (!finishedRoots.exec())
    {
      fail(finishedRoots, errorMessage);
      return std::nullopt;
    }
    while (finishedRoots.next())
    {
      finishedRootKeys.insert(finishedRoots.value(0).toByteArray());
    }
    if (finishedRoots.lastError().isValid())
    {
      fail(finishedRoots, errorMessage);
      return std::nullopt;
    }
    bool hasAddedExclusion = false;
    for (auto added = desiredExcluded.cbegin(); added != desiredExcluded.cend(); ++added)
    {
      if (!existingExcluded.contains(added.key()))
      {
        hasAddedExclusion = true;
        break;
      }
    }
    bool hasSwallowedExclusion = false;
    bool pureAdd = latest->state != DiscoverySessionState::Complete
                   && !journalBacked.value(0).toBool()
                   && existingIncluded.size() == desiredIncluded.size();
    for (auto row = existingIncluded.cbegin(); pureAdd && row != existingIncluded.cend(); ++row)
    {
      const auto kept = desiredIncluded.constFind(row.key());
      pureAdd = kept != desiredIncluded.cend() && kept->ordinal == row->ordinal
                && kept->rootVolumeSerial == row->rootVolumeSerial
                && kept->rootFileId == row->rootFileId;
    }
    for (auto row = existingExcluded.cbegin(); pureAdd && row != existingExcluded.cend(); ++row)
    {
      const auto kept = desiredExcluded.constFind(row.key());
      if (kept != desiredExcluded.cend())
      {
        pureAdd = kept->rootVolumeSerial == row->rootVolumeSerial
                  && kept->rootFileId == row->rootFileId;
      }
      else if (isSwallowedByDesiredExclusion(row->locator, desiredExcluded))
      {
        hasSwallowedExclusion = true;
      }
      else
      {
        pureAdd = false;
      }
    }
    pureAdd = pureAdd && (hasAddedExclusion || hasSwallowedExclusion);
    for (auto added = desiredExcluded.cbegin(); pureAdd && added != desiredExcluded.cend();
         ++added)
    {
      if (existingExcluded.contains(added.key()))
      {
        continue;
      }
      // Strictly inside an included root on an unfinished drive.  Equal to or
      // above a root would retire a whole root; outside every root would prune
      // rows no scan owns.
      bool inside = false;
      for (const DiscoveryScopeSeed& root : std::as_const(desiredIncluded))
      {
        const auto below = exclusionRelativeToIncludedScope(root.locator, added->locator);
        if (below && (below->isEmpty() || finishedRootKeys.contains(root.pathKey)))
        {
          inside = false;
          break;
        }
        inside = inside || below.has_value();
      }
      pureAdd = inside;
    }
    if (!pureAdd)
    {
      return std::nullopt;
    }
  }

  // Only shift frontier directory rows for retained included scopes whose
  // ordinal actually changed, so pure exclusion adds and unchanged roots never
  // rewrite scan_discovery_dirs.
  QVector<ExistingScope> removedIncluded;
  QSet<int> shiftedIncludedOrdinals;
  for (auto cursor = existingIncluded.cbegin(); cursor != existingIncluded.cend(); ++cursor)
  {
    const auto desired = desiredIncluded.constFind(cursor.key());
    if (desired == desiredIncluded.cend())
    {
      removedIncluded.push_back(cursor.value());
    }
    else if (desired->ordinal != cursor->ordinal)
    {
      shiftedIncludedOrdinals.insert(cursor->ordinal);
    }
  }

  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  constexpr int kOrdinalOffset = 1'000'000'000;
  QSqlQuery shiftScopes(database);
  shiftScopes.prepare(QStringLiteral(
    "UPDATE scan_discovery_scopes SET ordinal = ordinal + ? "
    "WHERE session_id = ?"));
  shiftScopes.bindValue(0, kOrdinalOffset);
  shiftScopes.bindValue(1, latest->id);
  if (!shiftScopes.exec())
  {
    rollback(database, shiftScopes, errorMessage);
    return std::nullopt;
  }

  bool affected = false;
  bool exclusionAdded = false;
  bool swallowedExclusionRemoved = false;
  bool coverageInvalidated = false;
  QVector<AddedExclusionWork> addedExclusions;
  QVector<CachedLocatorPruneState> cachePrunes;
  QSet<QString> queuedCachePruneKeys;
  const auto queueCachePrune = [&](const QString& locator) -> bool {
    const QString key = normalizePathForCompare(locator);
    if (!key.isEmpty() && queuedCachePruneKeys.contains(key))
    {
      return true;
    }
    CachedLocatorPruneState state;
    if (!prepareCachedLocatorPruneState(locator, &state, errorMessage))
    {
      return false;
    }
    if (!key.isEmpty())
    {
      queuedCachePruneKeys.insert(key);
    }
    cachePrunes.push_back(std::move(state));
    return true;
  };
  const auto locatorStillCovered = [&](const QString& locator) {
    const QString normalized = QDir::fromNativeSeparators(QDir::cleanPath(locator));
    for (const QString& retained : seed.retainedCacheScopes)
    {
      const QString root = QDir::fromNativeSeparators(QDir::cleanPath(retained));
      if (
        normalized.compare(root, Qt::CaseInsensitive) == 0
        || normalized.startsWith(root + u'/', Qt::CaseInsensitive))
      {
        return true;
      }
    }
    for (const DiscoveryScopeSeed& desired : std::as_const(desiredIncluded))
    {
      const QString root = QDir::fromNativeSeparators(QDir::cleanPath(desired.locator));
      if (
        normalized.compare(root, Qt::CaseInsensitive) == 0
        || normalized.startsWith(root + u'/', Qt::CaseInsensitive))
      {
        return true;
      }
    }
    return false;
  };

  // Delete removed included scopes' directories first so their ordinals are free
  // before any retained included scope remaps into them.
  for (const ExistingScope& removed : std::as_const(removedIncluded))
  {
    QSqlQuery removeDirectories(database);
    removeDirectories.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_dirs WHERE session_id = ? AND scope_ordinal = ?"));
    removeDirectories.bindValue(0, latest->id);
    removeDirectories.bindValue(1, removed.ordinal);
    if (!removeDirectories.exec())
    {
      rollback(database, removeDirectories, errorMessage);
      return std::nullopt;
    }
    QSqlQuery removeScope(database);
    removeScope.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_scopes "
      "WHERE session_id = ? AND scope_kind = 0 AND ordinal = ?"));
    removeScope.bindValue(0, latest->id);
    removeScope.bindValue(1, removed.ordinal + kOrdinalOffset);
    if (!removeScope.exec())
    {
      rollback(database, removeScope, errorMessage);
      return std::nullopt;
    }
    if (!locatorStillCovered(removed.locator) && !queueCachePrune(removed.locator))
    {
      database.rollback();
      return std::nullopt;
    }
    affected = true;
  }

  for (const int shiftedOrdinal : std::as_const(shiftedIncludedOrdinals))
  {
    QSqlQuery shiftDirectories(database);
    shiftDirectories.prepare(QStringLiteral(
      "UPDATE scan_discovery_dirs SET scope_ordinal = scope_ordinal + ? "
      "WHERE session_id = ? AND scope_ordinal = ?"));
    shiftDirectories.bindValue(0, kOrdinalOffset);
    shiftDirectories.bindValue(1, latest->id);
    shiftDirectories.bindValue(2, shiftedOrdinal);
    if (!shiftDirectories.exec())
    {
      rollback(database, shiftDirectories, errorMessage);
      return std::nullopt;
    }
  }

  for (auto cursor = existingIncluded.cbegin(); cursor != existingIncluded.cend(); ++cursor)
  {
    const ExistingScope& existing = cursor.value();
    const auto desired = desiredIncluded.constFind(cursor.key());
    if (desired == desiredIncluded.cend())
    {
      continue;
    }
    QSqlQuery remapScope(database);
    remapScope.prepare(QStringLiteral(
      "UPDATE scan_discovery_scopes SET ordinal = ?, locator = ?, "
      "root_volume_serial = ?, root_file_id = ?, volume_key = ? "
      "WHERE session_id = ? AND scope_kind = 0 AND ordinal = ?"));
    remapScope.bindValue(0, desired->ordinal);
    remapScope.bindValue(1, desired->locator);
    remapScope.bindValue(2, desired->rootVolumeSerial);
    remapScope.bindValue(3, desired->rootFileId);
    remapScope.bindValue(4, desired->volumeKey);
    remapScope.bindValue(5, latest->id);
    remapScope.bindValue(6, existing.ordinal + kOrdinalOffset);
    if (!remapScope.exec() || remapScope.numRowsAffected() != 1)
    {
      rollback(database, remapScope, errorMessage);
      return std::nullopt;
    }
    if (shiftedIncludedOrdinals.contains(existing.ordinal))
    {
      QSqlQuery remapDirectories(database);
      remapDirectories.prepare(QStringLiteral(
        "UPDATE scan_discovery_dirs SET scope_ordinal = ? "
        "WHERE session_id = ? AND scope_ordinal = ?"));
      remapDirectories.bindValue(0, desired->ordinal);
      remapDirectories.bindValue(1, latest->id);
      remapDirectories.bindValue(2, existing.ordinal + kOrdinalOffset);
      if (!remapDirectories.exec())
      {
        rollback(database, remapDirectories, errorMessage);
        return std::nullopt;
      }
    }
    const bool identityChanged =
      existing.rootVolumeSerial != desired->rootVolumeSerial
      || existing.rootFileId != desired->rootFileId;
    if (identityChanged)
    {
      QSqlQuery removeDirectories(database);
      removeDirectories.prepare(QStringLiteral(
        "DELETE FROM scan_discovery_dirs WHERE session_id = ? AND scope_ordinal = ?"));
      removeDirectories.bindValue(0, latest->id);
      removeDirectories.bindValue(1, desired->ordinal);
      if (!removeDirectories.exec())
      {
        rollback(database, removeDirectories, errorMessage);
        return std::nullopt;
      }
      if (!queueCachePrune(existing.locator))
      {
        database.rollback();
        return std::nullopt;
      }
      QSqlQuery seedRoot(database);
      seedRoot.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_dirs("
        "session_id, scope_ordinal, generation, relative_path, relative_path_key, "
        "volume_key, directory_file_id, state) VALUES(?, ?, ?, '', X'00', ?, ?, 0)"));
      seedRoot.bindValue(0, latest->id);
      seedRoot.bindValue(1, desired->ordinal);
      seedRoot.bindValue(2, latest->generation + 1);
      seedRoot.bindValue(3, desired->volumeKey);
      seedRoot.bindValue(4, desired->rootFileId);
      if (!seedRoot.exec())
      {
        rollback(database, seedRoot, errorMessage);
        return std::nullopt;
      }
      affected = true;
      coverageInvalidated = true;
    }
  }

  for (auto cursor = desiredIncluded.cbegin(); cursor != desiredIncluded.cend(); ++cursor)
  {
    if (existingIncluded.contains(cursor.key()))
    {
      continue;
    }
    const DiscoveryScopeSeed& desired = cursor.value();
    QSqlQuery addScope(database);
    addScope.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_scopes("
      "session_id, scope_kind, ordinal, locator, path_key, root_volume_serial, "
      "root_file_id, volume_key, enabled) VALUES(?, 0, ?, ?, ?, ?, ?, ?, 1)"));
    addScope.bindValue(0, latest->id);
    addScope.bindValue(1, desired.ordinal);
    addScope.bindValue(2, desired.locator);
    addScope.bindValue(3, desired.pathKey);
    addScope.bindValue(4, desired.rootVolumeSerial);
    addScope.bindValue(5, desired.rootFileId);
    addScope.bindValue(6, desired.volumeKey);
    if (!addScope.exec())
    {
      rollback(database, addScope, errorMessage);
      return std::nullopt;
    }
    QSqlQuery seedRoot(database);
    seedRoot.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_dirs("
      "session_id, scope_ordinal, generation, relative_path, relative_path_key, "
      "volume_key, directory_file_id, state) VALUES(?, ?, ?, '', X'00', ?, ?, 0)"));
    seedRoot.bindValue(0, latest->id);
    seedRoot.bindValue(1, desired.ordinal);
    seedRoot.bindValue(2, latest->generation + 1);
    seedRoot.bindValue(3, desired.volumeKey);
    seedRoot.bindValue(4, desired.rootFileId);
    if (!seedRoot.exec())
    {
      rollback(database, seedRoot, errorMessage);
      return std::nullopt;
    }
    affected = true;
    coverageInvalidated = true;
  }

  for (auto cursor = existingExcluded.cbegin(); cursor != existingExcluded.cend(); ++cursor)
  {
    const auto desired = desiredExcluded.constFind(cursor.key());
    if (
      desired != desiredExcluded.cend()
      && desired->rootVolumeSerial == cursor->rootVolumeSerial
      && desired->rootFileId == cursor->rootFileId)
    {
      QSqlQuery remap(database);
      remap.prepare(QStringLiteral(
        "UPDATE scan_discovery_scopes SET ordinal = ?, locator = ?, "
        "root_volume_serial = ?, root_file_id = ?, volume_key = ?, enabled = 1 "
        "WHERE session_id = ? AND scope_kind = 1 AND ordinal = ?"));
      remap.bindValue(0, desired->ordinal);
      remap.bindValue(1, desired->locator);
      remap.bindValue(2, desired->rootVolumeSerial);
      remap.bindValue(3, desired->rootFileId);
      remap.bindValue(4, desired->volumeKey);
      remap.bindValue(5, latest->id);
      remap.bindValue(6, cursor->ordinal + kOrdinalOffset);
      if (!remap.exec() || remap.numRowsAffected() != 1)
      {
        rollback(database, remap, errorMessage);
        return std::nullopt;
      }
      continue;
    }
    QSqlQuery remove(database);
    remove.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_scopes "
      "WHERE session_id = ? AND scope_kind = 1 AND path_key = ?"));
    remove.bindValue(0, latest->id);
    remove.bindValue(1, cursor.key());
    if (!remove.exec())
    {
      rollback(database, remove, errorMessage);
      return std::nullopt;
    }
    if (desired == desiredExcluded.cend())
    {
      if (isSwallowedByDesiredExclusion(cursor->locator, desiredExcluded))
      {
        swallowedExclusionRemoved = true;
        continue;
      }
      coverageInvalidated = true;
      for (const DiscoveryScopeSeed& included : std::as_const(desiredIncluded))
      {
        const QString relative = QDir(included.locator).relativeFilePath(cursor->locator);
        if (
          relative.isEmpty() || relative == QStringLiteral(".")
          || relative.startsWith(QStringLiteral("../"))
          || relative.startsWith(QStringLiteral("..\\")))
        {
          continue;
        }
        QSqlQuery seedDirectory(database);
        seedDirectory.prepare(QStringLiteral(
          "INSERT OR IGNORE INTO scan_discovery_dirs("
          "session_id, scope_ordinal, generation, relative_path, relative_path_key, volume_key, "
          "directory_file_id, state) VALUES(?, ?, ?, ?, ?, ?, ?, 0)"));
        seedDirectory.bindValue(0, latest->id);
        seedDirectory.bindValue(1, included.ordinal);
        seedDirectory.bindValue(2, latest->generation + 1);
        seedDirectory.bindValue(3, relative);
        seedDirectory.bindValue(4, cursor->pathKey);
        seedDirectory.bindValue(5, cursor->volumeKey);
        seedDirectory.bindValue(6, cursor->rootFileId);
        if (!seedDirectory.exec())
        {
          rollback(database, seedDirectory, errorMessage);
          return std::nullopt;
        }
        break;
      }
    }
    affected = true;
  }

  for (auto cursor = desiredExcluded.cbegin(); cursor != desiredExcluded.cend(); ++cursor)
  {
    const auto existing = existingExcluded.constFind(cursor.key());
    if (
      existing != existingExcluded.cend()
      && existing->rootVolumeSerial == cursor->rootVolumeSerial
      && existing->rootFileId == cursor->rootFileId)
    {
      continue;
    }
    AddedExclusionWork work;
    work.locator = cursor->locator;
    work.pathKey = cursor.key();
    for (const DiscoveryScopeSeed& included : std::as_const(desiredIncluded))
    {
      const std::optional<QString> relative =
        casePreservingRelativeToIncludedScope(included.locator, cursor->locator);
      if (!relative || relative->isEmpty())
      {
        continue;
      }
      const QString normalizedRelative = QString(*relative).replace(QLatin1Char('\\'), QLatin1Char('/'));
      work.relativeTargets.push_back(ExcludedRelativeTarget{
        .scopeOrdinal = included.ordinal,
        .scopeLocator = included.locator,
        .normalizedRelative = normalizedRelative,
        .escapedLikePrefix = escapeSqlLikeWithBang(normalizedRelative) + QStringLiteral("/%"),
      });
    }

    QSet<QString> observedLeafSpellings;
    if (
      !closeExcludedDirectoryIssuesInTransaction(
        database, latest->id, cursor->locator, cursor.key(), &observedLeafSpellings, errorMessage)
      || !collectObservedExclusionLeafSpellingsInTransaction(
        database, latest->id, cursor->locator, work.relativeTargets, &observedLeafSpellings,
        errorMessage)
      || !collectExcludedMembershipTargetsInTransaction(
        database, latest->id, cursor->locator, cursor.key(), observedLeafSpellings, &work,
        errorMessage))
    {
      database.rollback();
      return std::nullopt;
    }

    QSqlQuery add(database);
    add.prepare(QStringLiteral(
      "INSERT INTO scan_discovery_scopes("
      "session_id, scope_kind, ordinal, locator, path_key, root_volume_serial, root_file_id, "
      "volume_key, enabled) VALUES(?, 1, ?, ?, ?, ?, ?, ?, 1)"));
    add.bindValue(0, latest->id);
    add.bindValue(1, cursor->ordinal);
    add.bindValue(2, cursor->locator);
    add.bindValue(3, cursor->pathKey);
    add.bindValue(4, cursor->rootVolumeSerial);
    add.bindValue(5, cursor->rootFileId);
    add.bindValue(6, cursor->volumeKey);
    if (!add.exec())
    {
      rollback(database, add, errorMessage);
      return std::nullopt;
    }
    if (!queueCachePrune(cursor->locator))
    {
      database.rollback();
      return std::nullopt;
    }
    addedExclusions.push_back(std::move(work));
    exclusionAdded = true;
  }

  for (const DiscoveryVolumeSeed& volume : seed.volumes)
  {
    QSqlQuery addVolume(database);
    addVolume.prepare(QStringLiteral(
      "INSERT OR IGNORE INTO scan_discovery_volumes("
      "session_id, volume_key, volume_serial, journal_supported, journal_id, "
      "baseline_usn, cursor_usn, fence_usn, state) VALUES(?, ?, ?, ?, ?, ?, ?, 0, 0)"));
    addVolume.bindValue(0, latest->id);
    addVolume.bindValue(1, volume.volumeKey);
    addVolume.bindValue(2, volume.volumeSerial);
    addVolume.bindValue(3, volume.journalSupported ? 1 : 0);
    addVolume.bindValue(
      4, volume.journalSupported ? QVariant(volume.journalId) : QVariant());
    addVolume.bindValue(5, volume.baselineUsn);
    addVolume.bindValue(6, volume.baselineUsn);
    if (!addVolume.exec())
    {
      rollback(database, addVolume, errorMessage);
      return std::nullopt;
    }
  }
  QSqlQuery removeVolumes(database);
  removeVolumes.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_volumes WHERE session_id = ? AND NOT EXISTS("
    "SELECT 1 FROM scan_discovery_scopes AS scope WHERE scope.session_id = ? "
    "AND scope.enabled = 1 AND scope.volume_key = scan_discovery_volumes.volume_key)"));
  removeVolumes.bindValue(0, latest->id);
  removeVolumes.bindValue(1, latest->id);
  if (!removeVolumes.exec())
  {
    rollback(database, removeVolumes, errorMessage);
    return std::nullopt;
  }

  QSqlQuery updateSession(database);
  updateSession.prepare(
    coverageInvalidated
      ? QStringLiteral(
          "UPDATE scan_discovery_sessions SET configuration_digest = ?, "
          "authorization_epoch = ?, generation = generation + 1, state = 0, "
          "coverage_state = 0, completed_ms = NULL, updated_ms = ?, error = '' WHERE id = ?")
      : QStringLiteral(
          "UPDATE scan_discovery_sessions SET configuration_digest = ?, "
          "authorization_epoch = ?, updated_ms = ? WHERE id = ?"));
  updateSession.bindValue(0, seed.configurationDigest);
  updateSession.bindValue(1, QVariant::fromValue<qulonglong>(seed.authorizationEpoch));
  updateSession.bindValue(2, nowMs());
  updateSession.bindValue(3, latest->id);
  if (!updateSession.exec() || updateSession.numRowsAffected() != 1)
  {
    rollback(database, updateSession, errorMessage);
    return std::nullopt;
  }
  // Scopes now carry their final ordinals.  Keep archived issues joinable
  // (and close those whose location was removed) in the same transaction.
  if (!normalizeDirectoryIssuesInTransaction(database, latest->id, errorMessage))
  {
    database.rollback();
    return std::nullopt;
  }

  const int planGeneration = latest->generation;
  bool trackExactPlan = !affected && latest->candidateCountValid;
  const DiscoveryCandidatePlanState savedPlanState = latest->candidatePlanState;
  const qint64 savedDiscoveredCandidates = latest->discoveredCandidates;
  const qint64 savedUniqueCheckedCount = latest->uniqueCheckedCount;
  const bool savedUniqueCheckedCountValid = latest->uniqueCheckedCountValid;
  if (affected && !invalidateDiscoveryCandidatePlanInTransaction(database, latest->id, errorMessage))
  {
    database.rollback();
    return std::nullopt;
  }

  const int pageLimit = qBound(1, retirePageRows, 65'536);
  qint64 totalDebitedCandidates = 0;
  qint64 totalDebitedChecked = 0;
  bool planFailedClosed = false;
  bool moreRemaining = false;
  if (!addedExclusions.isEmpty() || !cachePrunes.isEmpty())
  {
    if (!retireExcludedWorkPageInTransaction(
          database, latest->id, planGeneration, trackExactPlan, pageLimit, addedExclusions,
          cachePrunes, totalDebitedCandidates, totalDebitedChecked, planFailedClosed,
          &moreRemaining, errorMessage))
    {
      database.rollback();
      return std::nullopt;
    }
  }

  if (trackExactPlan)
  {
    if (
      totalDebitedCandidates > savedDiscoveredCandidates
      || (savedUniqueCheckedCountValid && totalDebitedChecked > savedUniqueCheckedCount))
    {
      planFailedClosed = true;
    }
    if (planFailedClosed)
    {
      trackExactPlan = false;
      if (!invalidateDiscoveryCandidatePlanInTransaction(database, latest->id, errorMessage))
      {
        database.rollback();
        return std::nullopt;
      }
    }
    else if (moreRemaining)
    {
      // Crash/cancellation safety: while multi-page retirement is still in
      // flight, keep the stored candidate plan fail-closed until the final
      // page commits the exact debited totals.
      if (!invalidateDiscoveryCandidatePlanInTransaction(database, latest->id, errorMessage))
      {
        database.rollback();
        return std::nullopt;
      }
    }
    else if (totalDebitedCandidates > 0 || (savedUniqueCheckedCountValid && totalDebitedChecked > 0))
    {
      QSqlQuery debitPlan(database);
      debitPlan.prepare(QStringLiteral(
        "UPDATE scan_discovery_sessions SET discovered_candidates = ?, "
        "unique_checked_count = ?, updated_ms = ? "
        "WHERE id = ? AND generation = ? AND candidate_count_valid = 1"));
      debitPlan.bindValue(0, savedDiscoveredCandidates - totalDebitedCandidates);
      debitPlan.bindValue(
        1,
        savedUniqueCheckedCountValid ? (savedUniqueCheckedCount - totalDebitedChecked)
                                     : savedUniqueCheckedCount);
      debitPlan.bindValue(2, nowMs());
      debitPlan.bindValue(3, latest->id);
      debitPlan.bindValue(4, planGeneration);
      if (!debitPlan.exec() || debitPlan.numRowsAffected() != 1)
      {
        rollback(
          database,
          debitPlan.lastError().isValid()
            ? debitPlan.lastError().text()
            : QStringLiteral("The candidate plan debit could not be committed."),
          errorMessage);
        return std::nullopt;
      }
    }
  }

  if (!database.commit())
  {
    rollback(database, database.lastError().text(), errorMessage);
    return std::nullopt;
  }

  while (moreRemaining)
  {
    if (cancelled && cancelled())
    {
      if (handled != nullptr)
      {
        *handled = true;
      }
      if (changed != nullptr)
      {
        *changed = affected || exclusionAdded || swallowedExclusionRemoved;
      }
      return std::nullopt;
    }
    if (!database.transaction())
    {
      fail(database.lastError().text(), errorMessage);
      return std::nullopt;
    }
    if (!retireExcludedWorkPageInTransaction(
          database, latest->id, planGeneration, trackExactPlan, pageLimit, addedExclusions,
          cachePrunes, totalDebitedCandidates, totalDebitedChecked, planFailedClosed,
          &moreRemaining, errorMessage))
    {
      database.rollback();
      return std::nullopt;
    }
    if (
      planFailedClosed || totalDebitedCandidates > savedDiscoveredCandidates
      || (savedUniqueCheckedCountValid && totalDebitedChecked > savedUniqueCheckedCount))
    {
      trackExactPlan = false;
    }
    if (!moreRemaining && trackExactPlan)
    {
      QSqlQuery restorePlan(database);
      restorePlan.prepare(QStringLiteral(
        "UPDATE scan_discovery_sessions SET candidate_plan_state = ?, "
        "candidate_count_valid = 1, discovered_candidates = ?, "
        "unique_checked_count = ?, unique_checked_count_valid = ?, updated_ms = ? "
        "WHERE id = ? AND generation = ? AND configuration_digest = ? "
        "AND authorization_epoch = ? AND state <> 6"));
      restorePlan.bindValue(0, static_cast<int>(savedPlanState));
      restorePlan.bindValue(1, savedDiscoveredCandidates - totalDebitedCandidates);
      restorePlan.bindValue(
        2,
        savedUniqueCheckedCountValid ? (savedUniqueCheckedCount - totalDebitedChecked)
                                     : savedUniqueCheckedCount);
      restorePlan.bindValue(3, savedUniqueCheckedCountValid ? 1 : 0);
      restorePlan.bindValue(4, nowMs());
      restorePlan.bindValue(5, latest->id);
      restorePlan.bindValue(6, planGeneration);
      restorePlan.bindValue(7, seed.configurationDigest);
      restorePlan.bindValue(8, QVariant::fromValue<qulonglong>(seed.authorizationEpoch));
      if (!restorePlan.exec() || restorePlan.numRowsAffected() != 1)
      {
        rollback(
          database,
          restorePlan.lastError().isValid()
            ? restorePlan.lastError().text()
            : QStringLiteral("The debited candidate plan could not be restored."),
          errorMessage);
        return std::nullopt;
      }
    }
    if (!database.commit())
    {
      rollback(database, database.lastError().text(), errorMessage);
      return std::nullopt;
    }
  }

  if (handled != nullptr)
  {
    *handled = true;
  }
  if (changed != nullptr)
  {
    *changed = affected || exclusionAdded || swallowedExclusionRemoved;
  }
  return latestSession(database, errorMessage);
}

std::optional<ExcludedWorkRepairResult> DurableScanState::repairExcludedWork(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int maximumRows,
  QString* errorMessage)
{
  return repairExcludedWork(
    database, sessionId, QByteArray{}, maximumRows, errorMessage);
}

std::optional<ExcludedWorkRepairResult> DurableScanState::repairExcludedWork(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& expectedConfigurationDigest,
  const int maximumRows,
  QString* errorMessage)
{
  if (sessionId <= 0 || maximumRows <= 0)
  {
    fail(QStringLiteral("The excluded-work repair request is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!expectedConfigurationDigest.isEmpty() && expectedConfigurationDigest.size() != 32)
  {
    fail(
      QStringLiteral("The excluded-work repair configuration digest is invalid."),
      errorMessage);
    return std::nullopt;
  }
  constexpr int kMaximumRowsPerRepair = 4'096;
  const int rowLimit = qBound(1, maximumRows, kMaximumRowsPerRepair);

  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }

  QSqlQuery requestedSession(database);
  requestedSession.prepare(QStringLiteral(
    "SELECT configuration_digest FROM scan_discovery_sessions "
    "WHERE id = ? AND state <> 6"));
  requestedSession.bindValue(0, sessionId);
  if (!requestedSession.exec() || !requestedSession.next())
  {
    rollback(
      database,
      requestedSession.lastError().isValid()
        ? requestedSession.lastError().text()
        : QStringLiteral("The requested discovery session is not eligible for repair."),
      errorMessage);
    return std::nullopt;
  }
  const QByteArray requestedDigest = requestedSession.value(0).toByteArray();
  if (
    !expectedConfigurationDigest.isEmpty()
    && requestedDigest != expectedConfigurationDigest)
  {
    rollback(
      database,
      QStringLiteral(
        "The requested repair session does not match the current scan configuration."),
      errorMessage);
    return std::nullopt;
  }

  // Resolve the newest generation without allowing a tie to be selected by
  // an arbitrary row id.  A second compatible session at the same generation
  // is ambiguous and must not be mutated by a repair operation.
  QSqlQuery newestGeneration(database);
  newestGeneration.prepare(QStringLiteral(
    "SELECT MAX(generation) FROM scan_discovery_sessions "
    "WHERE configuration_digest = ? AND state <> 6"));
  newestGeneration.bindValue(0, requestedDigest);
  if (!newestGeneration.exec() || !newestGeneration.next())
  {
    rollback(database, newestGeneration, errorMessage);
    return std::nullopt;
  }
  if (newestGeneration.value(0).isNull())
  {
    rollback(
      database,
      QStringLiteral("No authoritative compatible discovery session exists."),
      errorMessage);
    return std::nullopt;
  }
  const int authoritativeGeneration = newestGeneration.value(0).toInt();
  QSqlQuery generationCount(database);
  generationCount.prepare(QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_sessions "
    "WHERE configuration_digest = ? AND generation = ? AND state <> 6"));
  generationCount.bindValue(0, requestedDigest);
  generationCount.bindValue(1, authoritativeGeneration);
  if (!generationCount.exec() || !generationCount.next())
  {
    rollback(database, generationCount, errorMessage);
    return std::nullopt;
  }
  if (generationCount.value(0).toLongLong() != 1)
  {
    rollback(
      database,
      QStringLiteral(
        "Excluded work cannot be repaired because compatible sessions are ambiguous."),
      errorMessage);
    return std::nullopt;
  }

  QSqlQuery authoritative(database);
  authoritative.prepare(QStringLiteral(
    "SELECT id FROM scan_discovery_sessions "
    "WHERE configuration_digest = ? AND state <> 6 "
    "ORDER BY generation DESC, id DESC LIMIT 1"));
  authoritative.bindValue(0, requestedDigest);
  if (
    !authoritative.exec() || !authoritative.next()
    || authoritative.value(0).toLongLong() != sessionId)
  {
    rollback(
      database,
      authoritative.lastError().isValid()
        ? authoritative.lastError().text()
        : QStringLiteral(
            "Excluded work may be repaired only for the authoritative compatible session."),
      errorMessage);
    return std::nullopt;
  }

  struct IncludedScope
  {
    int ordinal = 0;
    QString locator;
  };
  QVector<IncludedScope> includedScopes;
  QVector<QString> excludedLocators;
  QSqlQuery scopes(database);
  scopes.prepare(QStringLiteral(
    "SELECT scope_kind, ordinal, locator FROM scan_discovery_scopes "
    "WHERE session_id = ? AND enabled = 1 ORDER BY scope_kind, ordinal"));
  scopes.bindValue(0, sessionId);
  if (!scopes.exec())
  {
    rollback(database, scopes, errorMessage);
    return std::nullopt;
  }
  while (scopes.next())
  {
    if (scopes.value(0).toInt() == 0)
    {
      includedScopes.push_back(
        IncludedScope{scopes.value(1).toInt(), scopes.value(2).toString()});
    }
    else
    {
      excludedLocators.push_back(scopes.value(2).toString());
    }
  }
  if (scopes.lastError().isValid())
  {
    rollback(database, scopes, errorMessage);
    return std::nullopt;
  }

  struct RelativeExclusion
  {
    int scopeOrdinal = 0;
    QString relativePath;
  };
  QVector<RelativeExclusion> relativeExclusions;
  QStringList absoluteExclusions;
  struct CanonicalContainment
  {
    int scopeOrdinal = 0;
    QByteArray exactKey;
    QByteArray prefixKey;
    QByteArray upperKey;
  };
  QVector<CanonicalContainment> changePathKeys;
  QSet<QString> relativeKeys;
  QSet<QString> absoluteKeys;
  QSet<QString> canonicalDirectoryKeys;
  for (const QString& excludedLocator : std::as_const(excludedLocators))
  {
    const QString normalizedExcluded = normalizePathForCompare(excludedLocator);
    if (normalizedExcluded.isEmpty())
    {
      continue;
    }
    for (const IncludedScope& included : std::as_const(includedScopes))
    {
      const auto relative =
        exclusionRelativeToIncludedScope(included.locator, excludedLocator);
      if (!relative)
      {
        continue;
      }
      QString normalizedRelative = QString(*relative).replace(u'\\', u'/');
      while (normalizedRelative.startsWith(u'/'))
      {
        normalizedRelative.remove(0, 1);
      }
      const QString key =
        QString::number(included.ordinal) + u':' + normalizedRelative;
      if (!relativeKeys.contains(key))
      {
        relativeKeys.insert(key);
        relativeExclusions.push_back(
          RelativeExclusion{included.ordinal, normalizedRelative});
      }
      const QString normalizedIncluded = normalizePathForCompare(included.locator);
      const bool coversWholeIncluded = pathContains(normalizedExcluded, normalizedIncluded);
      const QString effectiveAbsolute =
        coversWholeIncluded ? normalizedIncluded : normalizedExcluded;
      if (effectiveAbsolute.isEmpty())
      {
        continue;
      }
      if (!absoluteKeys.contains(effectiveAbsolute))
      {
        absoluteKeys.insert(effectiveAbsolute);
        absoluteExclusions.push_back(effectiveAbsolute);
      }
      const QString casePreservingAbsolute =
        coversWholeIncluded ? included.locator : excludedLocator;
      const auto appendCanonicalContainment = [&](const QString& candidateLocator) {
        const auto parsedCandidate = parseWindowsAbsoluteLocator(QStringView(candidateLocator));
        if (!parsedCandidate)
        {
          return;
        }
        const QByteArray exactKey = parsedCandidate->binaryKey();
        const QByteArray prefixKey = computeBinaryDescendantPrefix(*parsedCandidate);
        const std::optional<QByteArray> upperKey = computeBinaryRangeUpper(prefixKey);
        if (!upperKey)
        {
          return;
        }
        const QString canonicalDirectoryKey =
          QString::number(included.ordinal) + QLatin1Char(':')
          + QString::fromLatin1(exactKey.toHex());
        if (!canonicalDirectoryKeys.contains(canonicalDirectoryKey))
        {
          canonicalDirectoryKeys.insert(canonicalDirectoryKey);
          changePathKeys.push_back(CanonicalContainment{
            included.ordinal,
            exactKey,
            prefixKey,
            *upperKey});
        }
      };
      // Frontier and file_directories keys preserve component case, while older
      // callers/fixtures may store lowercased keys; seek both indexed ranges
      // (deduplicated when identical).
      appendCanonicalContainment(casePreservingAbsolute);
      appendCanonicalContainment(effectiveAbsolute);
    }
  }

  if (relativeExclusions.isEmpty() && absoluteExclusions.isEmpty())
  {
    if (!database.commit())
    {
      rollback(database, database.lastError().text(), errorMessage);
      return std::nullopt;
    }
    return ExcludedWorkRepairResult{};
  }

  // The normal frontier path key is the canonical absolute locator key.  Scope
  // root rows carry the X'00' sentinel instead, which sorts below every
  // canonical WL01 key, so they are matched on a separate lane by their
  // relative path.  Keeping that lane apart means the textual check never
  // forces canonical rows through replace()/LIKE scans.  Binding
  // session/scope/generation lets SQLite seek the frontier UNIQUE index first.
  const QString canonicalDirectoryKeyPredicate = QStringLiteral(
    "length(d.relative_path_key)>=10 AND "
    "d.relative_path_key>=X'574C0101' AND d.relative_path_key<X'574C0103'");
  const QString rootSentinelKeyLane = QStringLiteral("d.relative_path_key < X'574C0101'");
  // A session can retain journal-backed frontier rows from an older
  // generation while a sibling volume is rebuilt. Enumerate the small set of
  // generations per affected scope, then bind each one in the existing
  // (session,scope,generation,path_key) unique index. This preserves the
  // bounded path-range seek without adding a large replacement index.
  QSet<int> affectedDirectoryScopeOrdinals;
  for (const CanonicalContainment& keys : std::as_const(changePathKeys))
  {
    affectedDirectoryScopeOrdinals.insert(keys.scopeOrdinal);
  }
  for (const RelativeExclusion& exclusion : std::as_const(relativeExclusions))
  {
    affectedDirectoryScopeOrdinals.insert(exclusion.scopeOrdinal);
  }
  QHash<int, QVector<int>> directoryGenerations;
  for (const int scopeOrdinal : std::as_const(affectedDirectoryScopeOrdinals))
  {
    bool firstGeneration = true;
    int lastGeneration = 0;
    for (;;)
    {
      QSqlQuery generation(database);
      const QString sql = firstGeneration
        ? QStringLiteral(
            "SELECT MIN(generation) FROM scan_discovery_dirs "
            "WHERE session_id=? AND scope_ordinal=?")
        : QStringLiteral(
            "SELECT MIN(generation) FROM scan_discovery_dirs "
            "WHERE session_id=? AND scope_ordinal=? AND generation>?");
      if (!generation.prepare(sql))
      {
        rollback(database, generation, errorMessage);
        return std::nullopt;
      }
      generation.bindValue(0, sessionId);
      generation.bindValue(1, scopeOrdinal);
      if (!firstGeneration)
      {
        generation.bindValue(2, lastGeneration);
      }
      if (!generation.exec() || !generation.next())
      {
        rollback(database, generation, errorMessage);
        return std::nullopt;
      }
      if (generation.value(0).isNull())
      {
        break;
      }
      const int currentGeneration = generation.value(0).toInt();
      if (currentGeneration <= 0 || (!firstGeneration && currentGeneration <= lastGeneration))
      {
        rollback(
          database,
          QStringLiteral("Excluded-work repair encountered an invalid directory generation."),
          errorMessage);
        return std::nullopt;
      }
      directoryGenerations[scopeOrdinal].push_back(currentGeneration);
      lastGeneration = currentGeneration;
      firstGeneration = false;
    }
  }
  // Keep canonical keys and non-canonical keys on separate query lanes so
  // canonical rows use directory/leaf index seeks without evaluating LIKE.
  const QString malformedDirKeyPredicate = QStringLiteral(
    "((d.dir_key<X'574C01' OR d.dir_key=X'574C01' OR d.dir_key>=X'574C02') "
    "AND (typeof(d.dir_key)<>'blob' OR length(d.dir_key)<4 "
    "OR substr(d.dir_key,1,3)<>X'574C01'))");

  // scan_stage_files is keyed by (last_seen_run,dir_id,leaf_name).  Walk its distinct
  // leading-key values with loose MIN seeks.  This includes orphan
  // stage rows (which an INNER JOIN to scan_runs would silently omit) without
  // scanning the whole stage index or materializing its path rows.
  QVector<qint64> stageRunIds;
  bool firstStageRun = true;
  qint64 lastStageRun = 0;
  for (;;)
  {
    QSqlQuery stageRun(database);
    const QString sql = firstStageRun
      ? QStringLiteral("SELECT MIN(last_seen_run) FROM scan_stage_files")
      : QStringLiteral(
          "SELECT MIN(last_seen_run) FROM scan_stage_files WHERE last_seen_run > ?");
    if (!stageRun.prepare(sql))
    {
      rollback(database, stageRun, errorMessage);
      return std::nullopt;
    }
    if (!firstStageRun)
    {
      stageRun.bindValue(0, lastStageRun);
    }
    if (!stageRun.exec() || !stageRun.next())
    {
      rollback(database, stageRun, errorMessage);
      return std::nullopt;
    }
    if (stageRun.value(0).isNull())
    {
      break;
    }
    lastStageRun = stageRun.value(0).toLongLong();
    stageRunIds.push_back(lastStageRun);
    firstStageRun = false;
  }
  const auto changeQueuePredicate = [&]() {
    QStringList clauses;
    clauses.reserve(changePathKeys.size());
    for ([[maybe_unused]] const auto& keys : std::as_const(changePathKeys))
    {
      clauses.push_back(QStringLiteral(
        "(old_path_key = ? OR new_path_key = ? OR "
        "(old_path_key >= ? AND old_path_key < ?) OR "
        "(new_path_key >= ? AND new_path_key < ?))"));
    }
    return clauses.join(QStringLiteral(" OR "));
  };
  const auto bindChangeQueuePredicate = [&](QSqlQuery& query, int& bindIndex) {
    for (const CanonicalContainment& keys : std::as_const(changePathKeys))
    {
      query.bindValue(bindIndex++, keys.exactKey);
      query.bindValue(bindIndex++, keys.exactKey);
      query.bindValue(bindIndex++, keys.prefixKey);
      query.bindValue(bindIndex++, keys.upperKey);
      query.bindValue(bindIndex++, keys.prefixKey);
      query.bindValue(bindIndex++, keys.upperKey);
    }
  };

  ExcludedWorkRepairResult result;
  int remainingRows = rowLimit;

  // Canonical frontier rows carry the full absolute locator key in
  // relative_path_key. Materialize only a bounded page of affected directory
  // IDs, then drive all child-file/spool work from that page. This keeps the
  // common path independent of the total frontier size. Scope-root rows with
  // the sentinel key are added through the separate indexed lane below.
  QSqlQuery directoryIdsScratch(database);
  if (!directoryIdsScratch.exec(QStringLiteral(
        "CREATE TEMP TABLE IF NOT EXISTS dedup_excluded_directory_ids("
        "directory_id INTEGER PRIMARY KEY) WITHOUT ROWID"))
      || !directoryIdsScratch.exec(QStringLiteral(
        "DELETE FROM temp.dedup_excluded_directory_ids")))
  {
    rollback(database, directoryIdsScratch, errorMessage);
    return std::nullopt;
  }
  int remainingDirectoryIds = rowLimit;
  const auto insertCanonicalDirectoryLane =
    [&](const CanonicalContainment& keys,
        const QString& predicate,
        const QByteArray& first,
        const QByteArray* second) {
      if (remainingDirectoryIds <= 0)
      {
        return true;
      }
      const QString sql = QStringLiteral(
        "INSERT OR IGNORE INTO temp.dedup_excluded_directory_ids(directory_id) "
        "SELECT d.id FROM scan_discovery_dirs AS d "
        "WHERE d.session_id=? AND d.scope_ordinal=? AND d.generation=? "
        "AND %1 AND %2 "
        "AND NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
        "WHERE child.parent_directory_id=d.id) LIMIT ?")
                              .arg(canonicalDirectoryKeyPredicate, predicate);
      for (const int generation : directoryGenerations.value(keys.scopeOrdinal))
      {
        if (remainingDirectoryIds <= 0)
        {
          break;
        }
        QSqlQuery insert(database);
        if (!insert.prepare(sql))
        {
          return rollback(database, insert, errorMessage);
        }
        int bindIndex = 0;
        insert.bindValue(bindIndex++, sessionId);
        insert.bindValue(bindIndex++, keys.scopeOrdinal);
        insert.bindValue(bindIndex++, generation);
        insert.bindValue(bindIndex++, first);
        if (second != nullptr)
        {
          insert.bindValue(bindIndex++, *second);
        }
        insert.bindValue(bindIndex, remainingDirectoryIds);
        if (!insert.exec())
        {
          return rollback(database, insert, errorMessage);
        }
        const int inserted = qMax(0, insert.numRowsAffected());
        remainingDirectoryIds -= qMin(remainingDirectoryIds, inserted);
      }
      return true;
    };
  for (const CanonicalContainment& keys : std::as_const(changePathKeys))
  {
    if (!insertCanonicalDirectoryLane(
          keys, QStringLiteral("d.relative_path_key=?"), keys.exactKey, nullptr)
        || !insertCanonicalDirectoryLane(
          keys,
          QStringLiteral("d.relative_path_key>=? AND d.relative_path_key<?"),
          keys.prefixKey,
          &keys.upperKey))
    {
      return std::nullopt;
    }
    if (remainingDirectoryIds <= 0)
    {
      break;
    }
  }
  if (remainingDirectoryIds > 0 && !relativeExclusions.isEmpty())
  {
    for (const RelativeExclusion& exclusion : std::as_const(relativeExclusions))
    {
      for (const int generation : directoryGenerations.value(exclusion.scopeOrdinal))
      {
        if (remainingDirectoryIds <= 0)
        {
          break;
        }
        QSqlQuery rootIds(database);
        const QString pathClause = exclusion.relativePath.isEmpty()
          ? QString()
          : QStringLiteral(
              " AND (replace(d.relative_path, '\\', '/') = ? COLLATE NOCASE OR "
              "replace(d.relative_path, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE)");
        const QString rootSql = QStringLiteral(
          "INSERT OR IGNORE INTO temp.dedup_excluded_directory_ids(directory_id) "
          "SELECT d.id FROM scan_discovery_dirs AS d "
          "WHERE d.session_id=? AND d.scope_ordinal=? AND d.generation=? AND %1%2 "
          "AND NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
          "WHERE child.parent_directory_id=d.id) LIMIT ?")
                                  .arg(rootSentinelKeyLane, pathClause);
        if (!rootIds.prepare(rootSql))
        {
          rollback(database, rootIds, errorMessage);
          return std::nullopt;
        }
        int bindIndex = 0;
        rootIds.bindValue(bindIndex++, sessionId);
        rootIds.bindValue(bindIndex++, exclusion.scopeOrdinal);
        rootIds.bindValue(bindIndex++, generation);
        if (!exclusion.relativePath.isEmpty())
        {
          rootIds.bindValue(bindIndex++, exclusion.relativePath);
          rootIds.bindValue(
            bindIndex++,
            escapeSqlLikeWithBang(exclusion.relativePath) + QStringLiteral("/%"));
        }
        rootIds.bindValue(bindIndex, remainingDirectoryIds);
        if (!rootIds.exec())
        {
          rollback(database, rootIds, errorMessage);
          return std::nullopt;
        }
        const int inserted = qMax(0, rootIds.numRowsAffected());
        remainingDirectoryIds -= qMin(remainingDirectoryIds, inserted);
      }
      if (remainingDirectoryIds <= 0)
      {
        break;
      }
    }
  }

  const auto retireDirectoryLinkedRows = [&](const QString& tableName) {
    if (remainingRows <= 0)
    {
      return true;
    }
    QSqlQuery retire(database);
    const QString sql =
      tableName == QStringLiteral("scan_discovery_file_spool")
        ? QStringLiteral(
            "DELETE FROM scan_discovery_file_spool "
            "WHERE (session_id,directory_id,entry_kind,entry_key) IN ("
            "SELECT work.session_id,work.directory_id,work.entry_kind,work.entry_key "
            "FROM temp.dedup_excluded_directory_ids AS affected "
            "CROSS JOIN scan_discovery_file_spool AS work "
            "WHERE work.session_id=? AND work.directory_id=affected.directory_id "
            "LIMIT ?)")
        : QStringLiteral(
            "DELETE FROM %1 WHERE id IN ("
            "SELECT work.id FROM temp.dedup_excluded_directory_ids AS affected "
            "CROSS JOIN %1 AS work "
            "WHERE work.session_id=? AND work.directory_id=affected.directory_id "
            "LIMIT ?)")
            .arg(tableName);
    if (!retire.prepare(sql))
    {
      return rollback(database, retire, errorMessage);
    }
    retire.bindValue(0, sessionId);
    retire.bindValue(1, remainingRows);
    if (!retire.exec())
    {
      return rollback(database, retire, errorMessage);
    }
    const int affected = qMax(0, retire.numRowsAffected());
    result.rowsRetired += affected;
    remainingRows -= qMin(remainingRows, affected);
    return true;
  };

  const auto retireCachedRows = [&](const QString& tableName) {
    if (remainingRows <= 0 || absoluteExclusions.isEmpty())
    {
      return true;
    }
    const bool stageTable = tableName == QStringLiteral("scan_stage_files");
    const auto retireLane = [&](const qint64 stageRunId,
                                const QString& predicate,
                                const auto& bindPredicate) {
      if (remainingRows <= 0)
      {
        return true;
      }
      QSqlQuery retire(database);
      const QString stagePrefix = stageTable
        ? QStringLiteral("w.last_seen_run=? AND ")
        : QString();
      const QString sql = QStringLiteral(
        "DELETE FROM %1 WHERE rowid IN ("
        "SELECT w.rowid FROM %1 AS w WHERE %2(%3) LIMIT ?)")
                            .arg(tableName, stagePrefix, predicate);
      if (!retire.prepare(sql))
      {
        return rollback(database, retire, errorMessage);
      }
      int bindIndex = 0;
      if (stageTable)
      {
        retire.bindValue(bindIndex++, stageRunId);
      }
      bindPredicate(retire, bindIndex);
      retire.bindValue(bindIndex, remainingRows);
      if (!retire.exec())
      {
        return rollback(database, retire, errorMessage);
      }
      const int affected = qMax(0, retire.numRowsAffected());
      result.rowsRetired += affected;
      remainingRows -= qMin(remainingRows, affected);
      return true;
    };
    const auto forEachRun = [&](const QString& predicate, const auto& bindPredicate) {
      if (stageTable)
      {
        for (const qint64 stageRunId : std::as_const(stageRunIds))
        {
          if (!retireLane(stageRunId, predicate, bindPredicate))
          {
            return false;
          }
          if (remainingRows <= 0)
          {
            break;
          }
        }
        return true;
      }
      return retireLane(0, predicate, bindPredicate);
    };

    // Exact and descendant canonical keys are intentionally separate
    // statements.  An OR between them prevents SQLite from using the
    // composite index for the directory-range seek.
    for (const CanonicalContainment& keys : std::as_const(changePathKeys))
    {
      if (const auto splitExact = dedup::splitBinaryPathKey(keys.exactKey))
      {
        if (!forEachRun(
              QStringLiteral(
                "w.dir_id=(SELECT dir_id FROM file_directories WHERE dir_key=?) "
                "AND w.leaf_name=?"),
              [&](QSqlQuery& query, int& bindIndex) {
                query.bindValue(bindIndex++, splitExact->dirKey);
                query.bindValue(bindIndex++, splitExact->leafName);
              }))
        {
          return false;
        }
      }
      if (!forEachRun(
            QStringLiteral(
              "w.dir_id IN (SELECT dir_id FROM file_directories WHERE dir_key>=? AND dir_key<?)"),
            [&](QSqlQuery& query, int& bindIndex) {
              query.bindValue(bindIndex++, keys.prefixKey);
              query.bindValue(bindIndex++, keys.upperKey);
            }))
      {
        return false;
      }
      if (remainingRows <= 0)
      {
        return true;
      }
    }

    // Every effective absolute locator is checked here, including locators
    // stored with a non-canonical dir_key.
    for (const QString& exclusion : std::as_const(absoluteExclusions))
    {
      const auto bindLiteralPath = [&](QSqlQuery& query, int& bindIndex) {
        query.bindValue(bindIndex++, exclusion);
        query.bindValue(
          bindIndex++, escapeSqlLikeWithBang(exclusion) + QStringLiteral("/%"));
      };
      const QString literalPathPredicate = QStringLiteral(
        "w.dir_id IN (SELECT d.dir_id FROM file_directories AS d WHERE %1) "
        "AND EXISTS (SELECT 1 FROM file_directories AS d WHERE d.dir_id=w.dir_id "
        "AND %1 AND (replace(d.dir_path || w.leaf_name, '\\', '/') = ? COLLATE NOCASE "
        "OR replace(d.dir_path || w.leaf_name, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE))")
        .arg(malformedDirKeyPredicate);
      if (!forEachRun(literalPathPredicate, bindLiteralPath))
      {
        return false;
      }
      if (remainingRows <= 0)
      {
        break;
      }
    }
    return true;
  };

  if (
    !retireDirectoryLinkedRows(QStringLiteral("scan_discovery_files"))
    || !retireDirectoryLinkedRows(QStringLiteral("scan_discovery_file_spool"))
    || !retireCachedRows(QStringLiteral("scan_stage_files"))
    || !retireCachedRows(QStringLiteral("scan_publish_files"))
    || !retireCachedRows(QStringLiteral("files")))
  {
    return std::nullopt;
  }
  if (remainingRows > 0 && !changePathKeys.isEmpty())
  {
    QSqlQuery retireChanges(database);
    const QString sql =
      QStringLiteral(
        "DELETE FROM scan_change_queue WHERE id IN ("
        "SELECT id FROM scan_change_queue WHERE session_id = ? AND (%1) "
        "ORDER BY id LIMIT ?)")
        .arg(changeQueuePredicate());
    if (!retireChanges.prepare(sql))
    {
      rollback(database, retireChanges, errorMessage);
      return std::nullopt;
    }
    int bindIndex = 0;
    retireChanges.bindValue(bindIndex++, sessionId);
    bindChangeQueuePredicate(retireChanges, bindIndex);
    retireChanges.bindValue(bindIndex, remainingRows);
    if (!retireChanges.exec())
    {
      rollback(database, retireChanges, errorMessage);
      return std::nullopt;
    }
    const int affected = qMax(0, retireChanges.numRowsAffected());
    result.rowsRetired += affected;
    remainingRows -= qMin(remainingRows, affected);
  }

  if (remainingRows > 0
      && (!relativeExclusions.isEmpty() || !changePathKeys.isEmpty()))
  {
    // Materialize one bounded leaf page and use it for both parent enqueue and
    // deletion.  Independent LIMIT queries can otherwise choose different
    // leaves after removing the depth sort, leaving a queued parent unrelated
    // to the child that was actually retired.
    QSqlQuery scratch(database);
    if (!scratch.exec(QStringLiteral(
          "CREATE TEMP TABLE IF NOT EXISTS dedup_excluded_directory_page("
          "directory_id INTEGER PRIMARY KEY,parent_directory_id INTEGER) WITHOUT ROWID"))
        || !scratch.exec(QStringLiteral(
          "DELETE FROM temp.dedup_excluded_directory_page")))
    {
      rollback(database, scratch, errorMessage);
      return std::nullopt;
    }

    int pageRows = 0;
    QSqlQuery canonicalPage(database);
    if (!canonicalPage.prepare(QStringLiteral(
          "INSERT INTO temp.dedup_excluded_directory_page(directory_id,parent_directory_id) "
          "SELECT d.id,d.parent_directory_id "
          "FROM temp.dedup_excluded_directory_ids AS affected "
          "CROSS JOIN scan_discovery_dirs AS d "
          "WHERE d.id=affected.directory_id "
          "AND NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
          "WHERE child.parent_directory_id=d.id) "
          "AND NOT EXISTS(SELECT 1 FROM scan_discovery_files AS file "
          "WHERE file.directory_id=d.id) "
          "AND NOT EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
          "WHERE spool.session_id=d.session_id AND spool.directory_id=d.id) LIMIT ?")))
    {
      rollback(database, canonicalPage, errorMessage);
      return std::nullopt;
    }
    canonicalPage.bindValue(0, remainingRows);
    if (!canonicalPage.exec())
    {
      rollback(database, canonicalPage, errorMessage);
      return std::nullopt;
    }
    pageRows = qMax(0, canonicalPage.numRowsAffected());
    if (pageRows > 0)
    {
      QSqlQuery enqueueParents(database);
      if (!enqueueParents.prepare(QStringLiteral(
            "INSERT OR IGNORE INTO scan_directory_completion_queue("
            "session_id,directory_id,queued_ms) "
            "SELECT parent.session_id,parent.id,? "
            "FROM temp.dedup_excluded_directory_page AS excluded "
            "CROSS JOIN scan_discovery_dirs AS parent "
            "WHERE parent.id=excluded.parent_directory_id "
            "AND parent.session_id=? AND parent.state=2 "
            "AND parent.pending_file_jobs=0")))
      {
        rollback(database, enqueueParents, errorMessage);
        return std::nullopt;
      }
      enqueueParents.bindValue(0, nowMs());
      enqueueParents.bindValue(1, sessionId);
      if (!enqueueParents.exec())
      {
        rollback(database, enqueueParents, errorMessage);
        return std::nullopt;
      }

      QSqlQuery retireDirectories(database);
      if (!retireDirectories.prepare(QStringLiteral(
            // The page was populated from this session and carries the
            // durable directory primary keys.  Let SQLite use the rowid
            // lookup directly; adding session_id here makes it choose the
            // broad session frontier index before consulting the bounded page.
            "DELETE FROM scan_discovery_dirs WHERE id IN("
            "SELECT directory_id FROM temp.dedup_excluded_directory_page)")))
      {
        rollback(database, retireDirectories, errorMessage);
        return std::nullopt;
      }
      if (!retireDirectories.exec())
      {
        rollback(database, retireDirectories, errorMessage);
        return std::nullopt;
      }
      const int affected = qMax(0, retireDirectories.numRowsAffected());
      result.rowsRetired += affected;
      remainingRows -= qMin(remainingRows, affected);
    }
  }

  // A retired excluded child can make a previously enumerated parent
  // complete. Propagate that state before the next lease is selected.
  if (!drainDirectoryCompletionQueueInTransaction(
         database, sessionId, kDirectoryCompletionBatchSize, errorMessage)
         .has_value())
  {
    database.rollback();
    return std::nullopt;
  }

  const auto hasCanonicalDirectoryRows = [&](bool* found) {
    *found = false;
    for (const CanonicalContainment& keys : std::as_const(changePathKeys))
    {
      const auto probe = [&](const QString& predicate, const QByteArray& first,
                             const QByteArray* second) {
        const QString sql = QStringLiteral(
          "SELECT 1 FROM scan_discovery_dirs AS d "
          "WHERE d.session_id=? AND d.scope_ordinal=? AND d.generation=? "
          "AND %1 AND %2 LIMIT 1")
                                  .arg(canonicalDirectoryKeyPredicate, predicate);
        for (const int generation : directoryGenerations.value(keys.scopeOrdinal))
        {
          QSqlQuery query(database);
          if (!query.prepare(sql))
          {
            return rollback(database, query, errorMessage);
          }
          int bindIndex = 0;
          query.bindValue(bindIndex++, sessionId);
          query.bindValue(bindIndex++, keys.scopeOrdinal);
          query.bindValue(bindIndex++, generation);
          query.bindValue(bindIndex++, first);
          if (second != nullptr)
          {
            query.bindValue(bindIndex++, *second);
          }
          if (!query.exec())
          {
            return rollback(database, query, errorMessage);
          }
          *found = query.next();
          if (*found)
          {
            return true;
          }
        }
        return true;
      };
      if (!probe(QStringLiteral("d.relative_path_key=?"), keys.exactKey, nullptr))
      {
        return false;
      }
      if (*found)
      {
        return true;
      }
      if (!probe(
            QStringLiteral("d.relative_path_key>=? AND d.relative_path_key<?"),
            keys.prefixKey,
            &keys.upperKey))
      {
        return false;
      }
      if (*found)
      {
        return true;
      }
    }
    return true;
  };
  const auto hasRootSentinelDirectoryRows = [&](bool* found) {
    *found = false;
    if (relativeExclusions.isEmpty())
    {
      return true;
    }
    for (const RelativeExclusion& exclusion : std::as_const(relativeExclusions))
    {
      const QString pathClause = exclusion.relativePath.isEmpty()
        ? QString()
        : QStringLiteral(
            " AND (replace(d.relative_path, '\\', '/') = ? COLLATE NOCASE OR "
            "replace(d.relative_path, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE)");
      const QString sql = QStringLiteral(
        "SELECT 1 FROM scan_discovery_dirs AS d "
        "WHERE d.session_id=? AND d.scope_ordinal=? AND d.generation=? AND %1%2 LIMIT 1")
                            .arg(rootSentinelKeyLane, pathClause);
      for (const int generation : directoryGenerations.value(exclusion.scopeOrdinal))
      {
        QSqlQuery query(database);
        if (!query.prepare(sql))
        {
          return rollback(database, query, errorMessage);
        }
        int bindIndex = 0;
        query.bindValue(bindIndex++, sessionId);
        query.bindValue(bindIndex++, exclusion.scopeOrdinal);
        query.bindValue(bindIndex++, generation);
        if (!exclusion.relativePath.isEmpty())
        {
          query.bindValue(bindIndex++, exclusion.relativePath);
          query.bindValue(
            bindIndex++,
            escapeSqlLikeWithBang(exclusion.relativePath) + QStringLiteral("/%"));
        }
        if (!query.exec())
        {
          return rollback(database, query, errorMessage);
        }
        if (query.next())
        {
          *found = true;
          return true;
        }
      }
    }
    return true;
  };
  const auto hasCachedRows = [&](const QString& tableName, bool* found) {
    *found = false;
    const bool stageTable = tableName == QStringLiteral("scan_stage_files");
    const auto probeLane = [&](const qint64 stageRunId,
                               const QString& predicate,
                               const auto& bindPredicate) {
      if (*found)
      {
        return true;
      }
      QSqlQuery query(database);
      const QString stagePrefix = stageTable
        ? QStringLiteral("w.last_seen_run=? AND ")
        : QString();
      const QString sql = QStringLiteral(
        "SELECT 1 FROM %1 AS w WHERE %2(%3) LIMIT 1")
                            .arg(tableName, stagePrefix, predicate);
      if (!query.prepare(sql))
      {
        return rollback(database, query, errorMessage);
      }
      int bindIndex = 0;
      if (stageTable)
      {
        query.bindValue(bindIndex++, stageRunId);
      }
      bindPredicate(query, bindIndex);
      if (!query.exec())
      {
        return rollback(database, query, errorMessage);
      }
      *found = query.next();
      return true;
    };
    const auto forEachRun = [&](const QString& predicate, const auto& bindPredicate) {
      if (stageTable)
      {
        for (const qint64 stageRunId : std::as_const(stageRunIds))
        {
          if (!probeLane(stageRunId, predicate, bindPredicate))
          {
            return false;
          }
          if (*found)
          {
            break;
          }
        }
        return true;
      }
      return probeLane(0, predicate, bindPredicate);
    };

    for (const CanonicalContainment& keys : std::as_const(changePathKeys))
    {
      if (const auto splitExact = dedup::splitBinaryPathKey(keys.exactKey))
      {
        if (!forEachRun(
              QStringLiteral(
                "w.dir_id=(SELECT dir_id FROM file_directories WHERE dir_key=?) "
                "AND w.leaf_name=?"),
              [&](QSqlQuery& query, int& bindIndex) {
                query.bindValue(bindIndex++, splitExact->dirKey);
                query.bindValue(bindIndex++, splitExact->leafName);
              }))
        {
          return false;
        }
        if (*found)
        {
          return true;
        }
      }
      if (!forEachRun(
            QStringLiteral(
              "w.dir_id IN (SELECT dir_id FROM file_directories WHERE dir_key>=? AND dir_key<?)"),
            [&](QSqlQuery& query, int& bindIndex) {
              query.bindValue(bindIndex++, keys.prefixKey);
              query.bindValue(bindIndex++, keys.upperKey);
            }))
      {
        return false;
      }
      if (*found)
      {
        return true;
      }
    }
    for (const QString& exclusion : std::as_const(absoluteExclusions))
    {
      const auto bindLiteralPath = [&](QSqlQuery& query, int& bindIndex) {
        query.bindValue(bindIndex++, exclusion);
        query.bindValue(
          bindIndex++, escapeSqlLikeWithBang(exclusion) + QStringLiteral("/%"));
      };
      const QString literalPathPredicate = QStringLiteral(
        "w.dir_id IN (SELECT d.dir_id FROM file_directories AS d WHERE %1) "
        "AND EXISTS (SELECT 1 FROM file_directories AS d WHERE d.dir_id=w.dir_id "
        "AND %1 AND (replace(d.dir_path || w.leaf_name, '\\', '/') = ? COLLATE NOCASE "
        "OR replace(d.dir_path || w.leaf_name, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE))")
        .arg(malformedDirKeyPredicate);
      if (!forEachRun(literalPathPredicate, bindLiteralPath))
      {
        return false;
      }
      if (*found)
      {
        break;
      }
    }
    return true;
  };

  bool moreRemaining = false;
  if (!hasRootSentinelDirectoryRows(&moreRemaining))
  {
    return std::nullopt;
  }
  if (!moreRemaining && !hasCanonicalDirectoryRows(&moreRemaining))
  {
    return std::nullopt;
  }
  for (
    const QString& table :
    {QStringLiteral("scan_stage_files"),
     QStringLiteral("scan_publish_files"),
     QStringLiteral("files")})
  {
    if (moreRemaining)
    {
      break;
    }
    if (!hasCachedRows(table, &moreRemaining))
    {
      return std::nullopt;
    }
  }
  if (!moreRemaining && !changePathKeys.isEmpty())
  {
    QSqlQuery changes(database);
    const QString sql =
      QStringLiteral(
        "SELECT 1 FROM scan_change_queue WHERE session_id = ? AND (%1) LIMIT 1")
        .arg(changeQueuePredicate());
    if (!changes.prepare(sql))
    {
      rollback(database, changes, errorMessage);
      return std::nullopt;
    }
    int bindIndex = 0;
    changes.bindValue(bindIndex++, sessionId);
    bindChangeQueuePredicate(changes, bindIndex);
    if (!changes.exec())
    {
      rollback(database, changes, errorMessage);
      return std::nullopt;
    }
    moreRemaining = changes.next();
  }
  if (result.rowsRetired > 0
      && !invalidateDiscoveryCandidatePlanInTransaction(database, sessionId, errorMessage))
  {
    database.rollback();
    return std::nullopt;
  }
  result.moreRemaining = moreRemaining;

  if (!database.commit())
  {
    rollback(database, database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  return result;
}

std::optional<DiscoverySession> DurableScanState::createJournalSuccessorSession(
  QSqlDatabase& database,
  const qint64 completedSessionId,
  const QByteArray& expectedConfigurationDigest,
  QString* errorMessage,
  const QHash<QByteArray, qint64>& capturedVolumeFences)
{
  if (completedSessionId <= 0 || expectedConfigurationDigest.size() != 32)
  {
    fail(QStringLiteral("The journal successor session request is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto failSuccessor = [&](const QString& message)
    -> std::optional<DiscoverySession> {
    database.rollback();
    fail(message, errorMessage);
    return std::nullopt;
  };

  QSqlQuery previous(database);
  if (!previous.prepare(QStringLiteral(
        "SELECT configuration_digest,generation,state,coverage_state,media_mode,"
        "authorization_epoch,candidate_plan_state,candidate_count_valid "
        "FROM scan_discovery_sessions WHERE id=? AND state<>6")))
  {
    return failSuccessor(previous.lastError().text());
  }
  previous.bindValue(0, completedSessionId);
  if (!previous.exec() || !previous.next())
  {
    return failSuccessor(
      previous.lastError().text().isEmpty()
        ? QStringLiteral("The completed discovery session was not found.")
        : previous.lastError().text());
  }
  const QByteArray configurationDigest = previous.value(0).toByteArray();
  const int generation = previous.value(1).toInt();
  const auto sessionState = static_cast<DiscoverySessionState>(previous.value(2).toInt());
  const auto coverageState = static_cast<DiscoveryCoverageState>(previous.value(3).toInt());
  const MediaMode mediaMode = static_cast<MediaMode>(previous.value(4).toInt());
  const quint64 authorizationEpoch = previous.value(5).toULongLong();
  const auto candidatePlanState =
    static_cast<DiscoveryCandidatePlanState>(previous.value(6).toInt());
  const bool candidateCountValid = previous.value(7).toBool();
  previous.finish();
  if (configurationDigest != expectedConfigurationDigest)
  {
    return failSuccessor(
      QStringLiteral("The completed discovery session does not match the current configuration."));
  }
  if (
    sessionState != DiscoverySessionState::Complete
    || coverageState != DiscoveryCoverageState::Complete
    || !((candidatePlanState == DiscoveryCandidatePlanState::Closed && candidateCountValid)
         || (candidatePlanState == DiscoveryCandidatePlanState::Partial && !candidateCountValid)))
  {
    return failSuccessor(
      QStringLiteral(
        "A journal successor requires complete coverage and a closed or invalidated candidate plan."));
  }
  if (generation <= 0 || generation == std::numeric_limits<int>::max())
  {
    return failSuccessor(QStringLiteral("The discovery generation cannot be advanced."));
  }

  // A successor must be based on the newest compatible snapshot.  Otherwise a
  // delayed journal callback could fork a stale generation and later win the
  // compatibility lookup by id ordering.
  QSqlQuery newer(database);
  if (!newer.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM scan_discovery_sessions "
        "WHERE configuration_digest=? AND state<>6 "
        "AND (generation>? OR (generation=? AND id>?)))")))
  {
    return failSuccessor(newer.lastError().text());
  }
  newer.bindValue(0, expectedConfigurationDigest);
  newer.bindValue(1, generation);
  newer.bindValue(2, generation);
  newer.bindValue(3, completedSessionId);
  if (!newer.exec() || !newer.next())
  {
    return failSuccessor(
      newer.lastError().text().isEmpty()
        ? QStringLiteral("The compatible-session ordering could not be checked.")
        : newer.lastError().text());
  }
  if (newer.value(0).toBool())
  {
    return failSuccessor(
      QStringLiteral("A newer compatible discovery session already exists."));
  }
  newer.finish();

  // completeSession() is the atomic proof for the old boundary: it refuses
  // to publish state=Complete while directory/file/journal work or unresolved
  // issues remain. Do not re-scan the completed frontier here; this successor
  // is intentionally an O(1)-with-respect-to-frontier operation.
  // An invalidated ledger has Partial/invalid counting metadata even when
  // that boundary completed safely. Its unknown membership stays untouched;
  // only the NEW, empty journal generation starts with a valid count.

  const int successorGeneration = generation + 1;
  const qint64 timestamp = nowMs();
  QSqlQuery successor(database);
  if (!successor.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_sessions("
        "configuration_digest,generation,state,coverage_state,media_mode,"
        "authorization_epoch,created_ms,updated_ms,completed_ms,error,"
        "discovered_candidates,candidate_plan_state,candidate_count_valid,"
        "unique_checked_count,unique_checked_count_valid) "
        "VALUES(?,?,?,0,?,?,?, ?,NULL,'',0,0,1,0,1)")))
  {
    return failSuccessor(successor.lastError().text());
  }
  successor.bindValue(0, configurationDigest);
  successor.bindValue(1, successorGeneration);
  successor.bindValue(2, static_cast<int>(DiscoverySessionState::JournalReconciliation));
  successor.bindValue(3, static_cast<int>(mediaMode));
  successor.bindValue(4, static_cast<qulonglong>(authorizationEpoch));
  successor.bindValue(5, timestamp);
  successor.bindValue(6, timestamp);
  if (!successor.exec())
  {
    return failSuccessor(successor.lastError().text());
  }
  const qint64 successorId = successor.lastInsertId().toLongLong();
  if (successorId <= 0)
  {
    return failSuccessor(QStringLiteral("The journal successor session id is invalid."));
  }

  QSqlQuery copyScopes(database);
  if (!copyScopes.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_scopes("
        "session_id,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
        "volume_key,enabled) "
        "SELECT ?,scope_kind,ordinal,locator,path_key,root_volume_serial,root_file_id,"
        "volume_key,enabled FROM scan_discovery_scopes WHERE session_id=?")))
  {
    return failSuccessor(copyScopes.lastError().text());
  }
  copyScopes.bindValue(0, successorId);
  copyScopes.bindValue(1, completedSessionId);
  if (!copyScopes.exec())
  {
    return failSuccessor(copyScopes.lastError().text());
  }

  QSqlQuery copyVolumes(database);
  if (!copyVolumes.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_volumes("
        "session_id,volume_key,volume_serial,journal_supported,journal_id,baseline_usn,"
        "cursor_usn,fence_usn,state,error) "
        "SELECT ?,volume_key,volume_serial,journal_supported,journal_id,baseline_usn,"
        "cursor_usn,fence_usn,state,error FROM scan_discovery_volumes WHERE session_id=?")))
  {
    return failSuccessor(copyVolumes.lastError().text());
  }
  copyVolumes.bindValue(0, successorId);
  copyVolumes.bindValue(1, completedSessionId);
  if (!copyVolumes.exec())
  {
    return failSuccessor(copyVolumes.lastError().text());
  }

  // A successor starts from the completed snapshot's cursor, but its journal
  // interval must be fenced at the caller's already-captured J1.  Install
  // those fences in this same transaction as the successor rows so a crash
  // cannot leave a new session with an ambiguous cursor/fence pair.  An
  // omitted entry is intentionally allowed for compatibility with older
  // callers; every entry that is supplied must bind to one copied, journal-
  // supported volume and must not regress its cursor or existing fence.
  for (auto fence = capturedVolumeFences.cbegin();
       fence != capturedVolumeFences.cend();
       ++fence)
  {
    const QByteArray& volumeKey = fence.key();
    const qint64 capturedFenceUsn = fence.value();
    if (volumeKey.isEmpty() || capturedFenceUsn < 0)
    {
      return failSuccessor(QStringLiteral("The captured journal fence is invalid."));
    }

    QSqlQuery currentVolume(database);
    if (!currentVolume.prepare(QStringLiteral(
          "SELECT journal_supported,cursor_usn,fence_usn "
          "FROM scan_discovery_volumes WHERE session_id=? AND volume_key=?")))
    {
      return failSuccessor(currentVolume.lastError().text());
    }
    currentVolume.bindValue(0, successorId);
    currentVolume.bindValue(1, volumeKey);
    if (!currentVolume.exec() || !currentVolume.next())
    {
      return failSuccessor(
        currentVolume.lastError().text().isEmpty()
          ? QStringLiteral("The captured journal volume was not copied.")
          : currentVolume.lastError().text());
    }
    const bool journalSupported = currentVolume.value(0).toBool();
    const qint64 currentCursorUsn = currentVolume.value(1).toLongLong();
    const qint64 currentFenceUsn = currentVolume.value(2).toLongLong();
    currentVolume.finish();
    if (!journalSupported)
    {
      return failSuccessor(
        QStringLiteral("A captured journal fence requires a supported volume."));
    }
    if (
      currentCursorUsn < 0 || currentFenceUsn < 0
      || currentCursorUsn > capturedFenceUsn
      || currentFenceUsn > capturedFenceUsn)
    {
      return failSuccessor(
        QStringLiteral("The captured journal fence would regress the successor checkpoint."));
    }

    QSqlQuery updateFence(database);
    if (!updateFence.prepare(QStringLiteral(
          "UPDATE scan_discovery_volumes SET fence_usn=?, state=CASE "
          "WHEN ? > cursor_usn THEN 2 ELSE 3 END "
          "WHERE session_id=? AND volume_key=? AND journal_supported=1")))
    {
      return failSuccessor(updateFence.lastError().text());
    }
    updateFence.bindValue(0, capturedFenceUsn);
    updateFence.bindValue(1, capturedFenceUsn);
    updateFence.bindValue(2, successorId);
    updateFence.bindValue(3, volumeKey);
    if (!updateFence.exec() || updateFence.numRowsAffected() != 1)
    {
      return failSuccessor(
        updateFence.lastError().text().isEmpty()
          ? QStringLiteral("The captured journal fence could not be installed.")
          : updateFence.lastError().text());
    }
  }

  if (!database.commit())
  {
    return failSuccessor(database.lastError().text());
  }
  return DiscoverySession{
    successorId,
    configurationDigest,
    successorGeneration,
    DiscoverySessionState::JournalReconciliation,
    DiscoveryCoverageState::Partial,
    mediaMode,
    authorizationEpoch,
    0,
    DiscoveryCandidatePlanState::Open,
    true,
    0,
    true,
  };
}

std::optional<DiscoverySession> DurableScanState::createBaselineSession(
  QSqlDatabase& database, const DiscoverySessionSeed& seed, QString* errorMessage)
{
  if (seed.configurationDigest.size() != 32 || seed.generation <= 0 || seed.scopes.isEmpty())
  {
    fail(QStringLiteral("The durable baseline seed is incomplete."), errorMessage);
    return std::nullopt;
  }

  QHash<QByteArray, QByteArray> volumeSerials;
  volumeSerials.reserve(seed.volumes.size());
  for (const DiscoveryVolumeSeed& volume : seed.volumes)
  {
    if (
      volume.volumeKey.isEmpty() || !validIdentity(volume.volumeSerial, 8)
      || (volume.journalSupported && volume.journalId.isEmpty()) || volume.baselineUsn < 0
      || volumeSerials.contains(volume.volumeKey))
    {
      fail(QStringLiteral("A durable volume seed is invalid or duplicated."), errorMessage);
      return std::nullopt;
    }
    volumeSerials.insert(volume.volumeKey, volume.volumeSerial);
  }
  for (const DiscoveryScopeSeed& scope : seed.scopes)
  {
    if (
      scope.scopeKind == 0 && scope.enabled
      && (!volumeSerials.contains(scope.volumeKey) || volumeSerials.value(scope.volumeKey) != scope.rootVolumeSerial))
    {
      fail(
        QStringLiteral("An enabled discovery root has no matching durable volume state."),
        errorMessage);
      return std::nullopt;
    }
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }

  QSqlQuery sessionQuery(database);
  if (!sessionQuery.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_sessions("
        "configuration_digest, generation, state, coverage_state, media_mode, "
        "authorization_epoch, created_ms, updated_ms, unique_checked_count, "
        "unique_checked_count_valid) VALUES(?, ?, 0, 0, ?, ?, ?, ?, 0, 1)")))
  {
    rollback(database, sessionQuery, errorMessage);
    return std::nullopt;
  }
  const qint64 timestamp = nowMs();
  sessionQuery.bindValue(0, seed.configurationDigest);
  sessionQuery.bindValue(1, seed.generation);
  sessionQuery.bindValue(2, static_cast<int>(seed.mediaMode));
  sessionQuery.bindValue(3, static_cast<qulonglong>(seed.authorizationEpoch));
  sessionQuery.bindValue(4, timestamp);
  sessionQuery.bindValue(5, timestamp);
  if (!sessionQuery.exec())
  {
    rollback(database, sessionQuery, errorMessage);
    return std::nullopt;
  }
  const qint64 sessionId = sessionQuery.lastInsertId().toLongLong();

  // A baseline is the only path that creates a new resumable configuration.
  // Retire older partial/fallback sessions in the same transaction so a
  // committed baseline can never coexist with another resumable frontier.
  // A fresh baseline may logically retire a no-lease session even when its
  // issue is unresolved; the independent archive preserves its evidence
  // while the GC cursor reclaims the superseded frontier in bounded pages.
  // Completed sessions with a leftover frontier remain state 5 and keep their
  // coverage/provenance fields. Session-row retirement is separate from the
  // frontier GC row budget: enumerate every old session here so the invariant
  // is exact even after repeated interrupted startup attempts.
  bool supersededLeaseBlocked = false;
  if (!markSupersededSessionsInTransaction(
        database,
        sessionId,
        nullptr,
        &supersededLeaseBlocked,
        std::numeric_limits<int>::max(),
        errorMessage))
  {
    database.rollback();
    return std::nullopt;
  }
  if (supersededLeaseBlocked)
  {
    rollback(
      database,
      QStringLiteral(
        "A superseded discovery session still has active leases; clear those leases before "
        "starting a new baseline."),
      errorMessage);
    return std::nullopt;
  }

  QSqlQuery scopeQuery(database);
  if (!scopeQuery.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_scopes("
        "session_id, scope_kind, ordinal, locator, path_key, root_volume_serial, root_file_id, "
        "volume_key, enabled) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?)")))
  {
    rollback(database, scopeQuery, errorMessage);
    return std::nullopt;
  }
  QSqlQuery directoryQuery(database);
  if (!directoryQuery.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_dirs("
        "session_id, scope_ordinal, generation, relative_path, relative_path_key, volume_key, "
        "directory_file_id, state) VALUES(?, ?, ?, '', ?, ?, ?, 0)")))
  {
    rollback(database, directoryQuery, errorMessage);
    return std::nullopt;
  }
  for (const DiscoveryScopeSeed& scope : seed.scopes)
  {
    if (
      scope.locator.isEmpty() || scope.pathKey.isEmpty()
      || !validScopeSeedIdentity(scope)
      || scope.volumeKey.isEmpty())
    {
      rollback(
        database, QStringLiteral("A durable scope seed has an invalid identity."), errorMessage);
      return std::nullopt;
    }
    scopeQuery.bindValue(0, sessionId);
    scopeQuery.bindValue(1, scope.scopeKind);
    scopeQuery.bindValue(2, scope.ordinal);
    scopeQuery.bindValue(3, scope.locator);
    scopeQuery.bindValue(4, scope.pathKey);
    scopeQuery.bindValue(5, scope.rootVolumeSerial);
    scopeQuery.bindValue(6, scope.rootFileId);
    scopeQuery.bindValue(7, scope.volumeKey);
    scopeQuery.bindValue(8, scope.enabled ? 1 : 0);
    if (!scopeQuery.exec())
    {
      rollback(database, scopeQuery, errorMessage);
      return std::nullopt;
    }
    if (scope.scopeKind == 0 && scope.enabled)
    {
      directoryQuery.bindValue(0, sessionId);
      directoryQuery.bindValue(1, scope.ordinal);
      directoryQuery.bindValue(2, seed.generation);
      directoryQuery.bindValue(3, QByteArray(1, '\0'));
      directoryQuery.bindValue(4, scope.volumeKey);
      directoryQuery.bindValue(5, scope.rootFileId);
      if (!directoryQuery.exec())
      {
        rollback(database, directoryQuery, errorMessage);
        return std::nullopt;
      }
    }
  }

  QSqlQuery volumeQuery(database);
  if (!volumeQuery.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_volumes("
        "session_id, volume_key, volume_serial, journal_supported, journal_id, baseline_usn, "
        "cursor_usn, fence_usn, state) VALUES(?, ?, ?, ?, ?, ?, ?, 0, 0)")))
  {
    rollback(database, volumeQuery, errorMessage);
    return std::nullopt;
  }
  for (const DiscoveryVolumeSeed& volume : seed.volumes)
  {
    if (
      volume.volumeKey.isEmpty() || !validIdentity(volume.volumeSerial, 8)
      || (volume.journalSupported && volume.journalId.isEmpty()))
    {
      rollback(
        database, QStringLiteral("A durable volume seed has an invalid identity."), errorMessage);
      return std::nullopt;
    }
    volumeQuery.bindValue(0, sessionId);
    volumeQuery.bindValue(1, volume.volumeKey);
    volumeQuery.bindValue(2, volume.volumeSerial);
    volumeQuery.bindValue(3, volume.journalSupported ? 1 : 0);
    volumeQuery.bindValue(4, volume.journalSupported ? QVariant(volume.journalId) : QVariant());
    volumeQuery.bindValue(5, volume.baselineUsn);
    volumeQuery.bindValue(6, volume.baselineUsn);
    if (!volumeQuery.exec())
    {
      rollback(database, volumeQuery, errorMessage);
      return std::nullopt;
    }
  }
  if (!database.commit())
  {
    rollback(database, database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  return DiscoverySession{
    sessionId,
    seed.configurationDigest,
    seed.generation,
    DiscoverySessionState::BaselineDiscovery,
    DiscoveryCoverageState::Partial,
    seed.mediaMode,
    seed.authorizationEpoch,
    0,
    DiscoveryCandidatePlanState::Open,
    true,
    0,
    true};
}

}  // namespace dedup
