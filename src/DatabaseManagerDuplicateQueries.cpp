#include "DatabaseManager.h"

#include "DatabaseManagerInternal.h"
#include "DatabaseSchema.h"
#include "PathUtils.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QMetaType>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
#include <QtCore/QUrl>
#include <QtCore/QUuid>
#include <QtCore/QtGlobal>
#include <QtCore/QVariant>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>

using namespace dedup::db_internal;

namespace {

// Columns 0-10 of a duplicate-group aggregate or summary row; nullopt for an invalid digest.
std::optional<dedup::DuplicateGroup> duplicateGroupFromQuery(const QSqlQuery& query)
{
  const auto hashHex = sha256HexFromDatabaseValue(query.value(0));
  if (!hashHex)
    return std::nullopt;
  dedup::DuplicateGroup group;
  group.hashHex = *hashHex;
  group.sizeBytes = query.value(1).toLongLong();
  group.mediaType = static_cast<dedup::MediaType>(query.value(2).toInt());
  group.width = query.value(3).toInt();
  group.height = query.value(4).toInt();
  group.occurrences = query.value(5).toInt();
  group.totalBytes = query.value(6).toLongLong();
  group.oldestMs = query.value(7).toLongLong();
  group.newestMs = query.value(8).toLongLong();
  group.samplePath = query.value(9).toString();
  group.containsPartialResult = query.value(10).toInt() != 0;
  group.key = dedup::buildGroupKey(
    group.hashHex, group.sizeBytes, group.mediaType, group.width, group.height);
  return group;
}

QString escapeLikeLiteralPattern(const QString& raw)
{
  QString escaped;
  escaped.reserve(raw.size() + 8);
  escaped.append(QLatin1Char('%'));
  for (const QChar ch : raw)
  {
    if (ch == QLatin1Char('\\') || ch == QLatin1Char('%') || ch == QLatin1Char('_'))
      escaped.append(QLatin1Char('\\'));
    escaped.append(ch);
  }
  escaped.append(QLatin1Char('%'));
  return escaped;
}

struct SamplePathSearchFilter final
{
  bool active = false;
  QString predicate;
  QString pattern;
};

SamplePathSearchFilter buildSamplePathSearchFilter(const QString& searchQuery)
{
  const QString trimmedSearch = searchQuery.trimmed();
  if (trimmedSearch.isEmpty())
    return {};
  bool hasNonAsciiCase = false;
  const QString globInner = dedup::buildCaseBlindSqlGlobPattern(
    QStringView(trimmedSearch), /*normalizeSeparators=*/false, &hasNonAsciiCase);
  if (hasNonAsciiCase)
  {
    return {
      true,
      QStringLiteral("LOWER(sample_path) GLOB ?"),
      QLatin1Char('*') + globInner + QLatin1Char('*')};
  }
  return {
    true,
    QStringLiteral("sample_path LIKE ? ESCAPE '\\'"),
    escapeLikeLiteralPattern(trimmedSearch)};
}

struct SummaryOverviewAggregates final
{
  qint64 totalGroupCount = 0;
  qint64 totalReclaimableBytes = 0;
  qint64 photoGroupCount = 0;
  qint64 photoReclaimableBytes = 0;
  qint64 videoGroupCount = 0;
  qint64 videoReclaimableBytes = 0;
  qint64 highCopyGroupCount = 0;
  qint64 highCopyReclaimableBytes = 0;
};

QString summaryOverviewSelectColumnsSql()
{
  return QStringLiteral(
    "COUNT(*),"
    "COALESCE(SUM(CASE WHEN total_size > size_bytes THEN total_size - size_bytes ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN media_type = 1 THEN 1 ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN media_type = 1 AND total_size > size_bytes THEN total_size - size_bytes ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN media_type = 2 THEN 1 ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN media_type = 2 AND total_size > size_bytes THEN total_size - size_bytes ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN copies >= 10 THEN 1 ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN copies >= 10 AND total_size > size_bytes THEN total_size - size_bytes ELSE 0 END),0)");
}

bool readSummaryOverviewAggregates(
  QSqlQuery& query, SummaryOverviewAggregates* out)
{
  if (!query.next())
    return false;
  out->totalGroupCount = query.value(0).toLongLong();
  out->totalReclaimableBytes = query.value(1).toLongLong();
  out->photoGroupCount = query.value(2).toLongLong();
  out->photoReclaimableBytes = query.value(3).toLongLong();
  out->videoGroupCount = query.value(4).toLongLong();
  out->videoReclaimableBytes = query.value(5).toLongLong();
  out->highCopyGroupCount = query.value(6).toLongLong();
  out->highCopyReclaimableBytes = query.value(7).toLongLong();
  return true;
}

void ensureDuplicateGroupsSummarySortIndex(
  const QSqlDatabase& db, const int groupSort, const dedup::MediaMode mode,
  const std::atomic_bool* cancelToken)
{
  if (groupSort < 0 || groupSort > 7)
    return;
  const auto cancelled = [&]() { return cancelToken != nullptr && cancelToken->load(); };
  if (cancelled())
    return;
  const bool filterMedia = mode == dedup::MediaMode::Photos || mode == dedup::MediaMode::Videos;
  const QString indexName = filterMedia
                              ? QStringLiteral("groups_media_sort_%1").arg(groupSort)
                              : QStringLiteral("groups_sort_%1").arg(groupSort);
  {
    QSqlQuery check(db);
    if (!check.prepare(QStringLiteral(
          "SELECT 1 FROM sqlite_schema WHERE type='index' AND name=? LIMIT 1")))
      return;
    check.addBindValue(indexName);
    if (!check.exec() || check.next())
      return;
  }
  if (cancelled())
    return;
  QString orderColumns = duplicateGroupOrderByClause(groupSort);
  if (filterMedia)
  {
    // With WHERE media_type = ?, SQLite treats media_type as constant in ORDER BY.
    // Removing the redundant tie-break column lets the planner satisfy every term
    // (including trailing width/height) from the index without a TEMP B-TREE.
    orderColumns.replace(QStringLiteral(", media_type ASC"), QString());
  }
  const QString createSql =
    QStringLiteral("CREATE INDEX IF NOT EXISTS ") + indexName + QStringLiteral(" ON groups(")
    + (filterMedia ? QStringLiteral("media_type, ") : QString())
    + orderColumns + QLatin1Char(')');
  QString filePath = db.databaseName();
  if (filePath.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive))
    filePath = QUrl(filePath).toLocalFile();
  if (filePath.isEmpty() || filePath == QStringLiteral(":memory:")
      || !QFileInfo(filePath).isFile())
  {
    QSqlQuery queryOnly(db);
    if (queryOnly.exec(QStringLiteral("PRAGMA query_only")) && queryOnly.next()
        && queryOnly.value(0).toInt() == 0)
    {
      queryOnly.finish();
      QSqlQuery create(db);
      static_cast<void>(create.exec(createSql));
    }
    return;
  }
  // A read-only summary handle (DuplicateQueryService::readSummary) cannot run
  // DDL directly. Open a brief read-write connection with rollback journal +
  // FULL so an interrupted build rolls back cleanly on the next read-write
  // attach; any lock or read-only failure simply falls back to scanning groups.
  const QString writerName =
    QStringLiteral("summary_lazy_index_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  {
    QSqlDatabase writer = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), writerName);
    writer.setDatabaseName(filePath);
    if (writer.open())
    {
      QSqlQuery pragma(writer);
      if (pragma.exec(QStringLiteral("PRAGMA busy_timeout = 250"))
          && pragma.exec(QStringLiteral("PRAGMA journal_mode = DELETE"))
          && pragma.exec(QStringLiteral("PRAGMA synchronous = FULL"))
          && pragma.exec(QStringLiteral("PRAGMA temp_store = FILE"))
          && pragma.exec(QStringLiteral("PRAGMA cache_size = -65536"))
          && !cancelled())
      {
        static_cast<void>(pragma.exec(createSql));
      }
      pragma.finish();
      writer.close();
    }
  }
  QSqlDatabase::removeDatabase(writerName);
}

}  // namespace

QVector<dedup::DuplicateGroup> DatabaseManager::loadDuplicateGroupsFromDatabase(
  const QSqlDatabase& db,
  dedup::MediaMode mode,
  const QStringList& scopes,
  const QStringList& excludedScopes,
  int maxGroups,
  QString* errorMessage,
  const std::atomic_bool* cancelToken,
  int groupSort,
  int offsetGroups,
  qint64* totalGroupCount,
  const bool includeTotalGroupCount,
  const int minimumCopies,
  qint64* matchingGroupCount,
  const QString& searchQuery)
{
  QVector<dedup::DuplicateGroup> groups;
  if (totalGroupCount != nullptr)
  {
    *totalGroupCount = 0;
  }
  if (matchingGroupCount != nullptr)
    *matchingGroupCount = 0;
  if (minimumCopies < 2)
  {
    if (errorMessage != nullptr)
      *errorMessage = QStringLiteral("The minimum duplicate copy count is invalid.");
    return groups;
  }
  offsetGroups = qMax(0, offsetGroups);
  if (maxGroups == 0 && !includeTotalGroupCount)
    return groups;
  if (maxGroups > 0)
  {
    groups.reserve(qMin(maxGroups, 4096));
  }
  auto cancellationRequested = [&]() { return cancelToken != nullptr && cancelToken->load(); };

  if (cancellationRequested())
  {
    return groups;
  }

  const SamplePathSearchFilter searchFilter = buildSamplePathSearchFilter(searchQuery);
  const QString searchClause =
    searchFilter.active ? QStringLiteral(" AND ") + searchFilter.predicate : QString();

  const dedup::ScopeLikeFilter scopeFilter = dedup::buildScopeLikeFilter(scopes);
  const dedup::ScopeLikeFilter excludedScopeFilter = dedup::buildScopeLikeFilter(excludedScopes);
  QSqlQuery query(db);
  query.setForwardOnly(true);
  const QString aggregate = duplicateGroupsAggregateSql(
    db, mode, scopes, excludedScopes, DuplicateGroupsAggregateSource::Files);
  QString sql;
  if (includeTotalGroupCount)
  {
    // Materialize once inside SQLite, not in the client. The totals side of
    // this join also supplies exact counts when the requested page is empty.
    sql = QStringLiteral("WITH duplicate_groups AS MATERIALIZED (") + aggregate
      + QStringLiteral("), totals AS (SELECT COUNT(*) AS total_groups,"
                       "COALESCE(SUM(copies >= ?")
      + searchClause
      + QStringLiteral("),0) AS matching_groups FROM duplicate_groups),"
                       "page AS (SELECT * FROM duplicate_groups WHERE copies >= ?")
      + searchClause
      + QStringLiteral(" ORDER BY ")
      + duplicateGroupOrderByClause(groupSort);
  }
  else
    sql = QStringLiteral("SELECT * FROM (") + aggregate
      + QStringLiteral(") WHERE copies >= ?") + searchClause
      + QStringLiteral(" ORDER BY ") + duplicateGroupOrderByClause(groupSort);
  if (maxGroups >= 0)
  {
    sql += QStringLiteral(" LIMIT ? OFFSET ?");
  }
  if (includeTotalGroupCount)
    sql += QStringLiteral(") SELECT page.*,totals.total_groups,totals.matching_groups "
                          "FROM totals LEFT JOIN page ON 1 ORDER BY ")
      + duplicateGroupOrderByClause(groupSort);

  if (!query.prepare(sql))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return groups;
  }
  if (cancellationRequested())
  {
    return groups;
  }
  int bindIndex = 0;
  for (const QString& value : scopeFilter.values)
  {
    query.bindValue(bindIndex, value);
    bindIndex += 1;
  }
  for (const QString& value : excludedScopeFilter.values)
  {
    query.bindValue(bindIndex, value);
    bindIndex += 1;
  }
  if (includeTotalGroupCount)
  {
    query.bindValue(bindIndex++, minimumCopies);
    if (searchFilter.active)
      query.bindValue(bindIndex++, searchFilter.pattern);
  }
  query.bindValue(bindIndex++, minimumCopies);
  if (searchFilter.active)
    query.bindValue(bindIndex++, searchFilter.pattern);
  if (maxGroups >= 0)
  {
    query.bindValue(bindIndex++, maxGroups);
    query.bindValue(bindIndex, offsetGroups);
  }

  if (!query.exec())
  {
    if (cancellationRequested())
    {
      query.finish();
      return groups;
    }
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return groups;
  }
  if (cancellationRequested())
  {
    query.finish();
    return groups;
  }

  while (query.next())
  {
    if (cancellationRequested())
    {
      query.finish();
      groups.clear();
      return groups;
    }
    if (includeTotalGroupCount)
    {
      if (totalGroupCount != nullptr)
        *totalGroupCount = query.value(11).toLongLong();
      if (matchingGroupCount != nullptr)
        *matchingGroupCount = query.value(12).toLongLong();
    }
    if (auto group = duplicateGroupFromQuery(query))
      groups.push_back(std::move(*group));
  }

  if (query.lastError().isValid() && errorMessage != nullptr)
    *errorMessage = query.lastError().text();

  return groups;
}

bool DatabaseManager::buildDuplicateGroupsSummaryFromDatabase(
  const QSqlDatabase& db, const QString& manifestPath, const std::function<QString()>& snapshotCacheKey,
  const dedup::MediaMode /*mode*/, const QStringList& scopes, const QStringList& excludedScopes,
  QString* errorMessage, const std::atomic_bool* cancelToken, QStringList* phaseTimings,
  const int indexedSort, const std::function<GroupsSummaryStamp()>& durableStamp)
{
  // Persisted summaries always materialize MediaMode::Both; media_type filters apply at query time.
  constexpr dedup::MediaMode summaryMode = dedup::MediaMode::Both;
  const auto cancelled = [&]() { return cancelToken != nullptr && cancelToken->load(); };
  bool attached = false;
  bool transaction = false;
  QSqlQuery query(db);
  const auto exec = [&](const QString& sql) {
    if (cancelled())
      return false;
    if (query.exec(sql))
      return !cancelled();
    if (errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return false;
  };
  QElapsedTimer phase;
  const auto finishPhase = [&](const QString& name) {
    if (phaseTimings != nullptr)
      phaseTimings->append(name + QLatin1Char('=') + QString::number(phase.restart()));
  };
  // The main connection was opened read-only. Only the disposable attachment
  // and the candidate TEMP table may be written while its snapshot is held.
  const auto restore = qScopeGuard([&]() {
    query.finish();
    if (transaction)
      query.exec(QStringLiteral("ROLLBACK"));
    query.exec(QStringLiteral("DROP TABLE IF EXISTS temp.group_summary_candidates"));
    query.exec(QStringLiteral("DROP TABLE IF EXISTS temp.eligible_dirs"));
    if (attached)
      query.exec(QStringLiteral("DETACH DATABASE group_summary"));
    query.exec(QStringLiteral("PRAGMA query_only = ON"));
    // Qt's bundled SQLite defaults.
    query.exec(QStringLiteral("PRAGMA threads = 0"));
    query.exec(QStringLiteral("PRAGMA main.cache_size = -2000"));
    query.exec(QStringLiteral("PRAGMA temp.cache_size = -2000"));
  });
  // The sorter's run size comes from main's cache_size (64 MiB runs) for step 2
  // and CREATE INDEX; temp holds eligible_dirs, group_summary_candidates, and
  // the GROUP BY temp B-tree while temp_store = FILE still spills past 128 MiB.
  if (!exec(QStringLiteral("PRAGMA query_only = OFF"))
      || !exec(QStringLiteral("PRAGMA temp_store = FILE"))
      || !exec(QStringLiteral("PRAGMA main.cache_size = -65536"))
      || !exec(QStringLiteral("PRAGMA temp.cache_size = -131072"))
      || !exec(QStringLiteral("PRAGMA threads = 0")))
    return false;
  if (!query.prepare(QStringLiteral("ATTACH DATABASE ? AS group_summary")))
  {
    if (errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return false;
  }
  query.addBindValue(manifestPath);
  if (!query.exec())
  {
    if (errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return false;
  }
  attached = true;
  // A rollback journal keeps an interrupted build atomic: a killed helper leaves
  // a hot journal that restores the empty reservation instead of a torn file
  // whose key could already be stamped. The empty file journals almost nothing.
  // FULL makes the committed file durable, since a later session may adopt it.
  if (!exec(QStringLiteral("PRAGMA group_summary.journal_mode = DELETE"))
      || !exec(QStringLiteral("PRAGMA group_summary.synchronous = FULL"))
      || !exec(QStringLiteral("PRAGMA group_summary.cache_size = -131072"))
      || !exec(QStringLiteral("BEGIN")))
    return false;
  transaction = true;
  // Derive eligibility identity after BEGIN so the key, the durable stamp and
  // every summary row describe the same committed source snapshot.
  const QString cacheKey = snapshotCacheKey();
  if (cacheKey.isEmpty())
  {
    if (errorMessage != nullptr)
      *errorMessage = QStringLiteral("The duplicate-group summary snapshot key is unavailable.");
    return false;
  }
  const GroupsSummaryStamp stamp = durableStamp ? durableStamp() : GroupsSummaryStamp{};
  phase.start();
  // Pre-filter directories once per build rather than evaluating scope LIKEs,
  // sweep availability, and full-path protection on every candidate file row.
  const auto scopeFilter = dedup::buildScopeLikeFilter(scopes);
  const auto excludedFilter = dedup::buildScopeLikeFilter(excludedScopes);
  if (!exec(duplicateGroupsSummaryEligibleDirsDdl()))
    return false;
  if (!query.prepare(duplicateGroupsSummaryEligibleDirsSql(db, scopes, excludedScopes)))
  {
    if (errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return false;
  }
  for (const QString& value : scopeFilter.values)
    query.addBindValue(value);
  for (const QString& value : excludedFilter.values)
    query.addBindValue(value);
  if (!query.exec() || cancelled())
  {
    if (!cancelled() && errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return false;
  }
  query.finish();
  finishPhase(QStringLiteral("dirs"));
  bool hasActiveFindings = false;
  {
    QSqlDatabase database = db;
    QString tableError;
    if (tableExists(database, QStringLiteral("main"),
                    QStringLiteral("cache_validation_findings"), &tableError)
        && tableError.isEmpty())
    {
      QSqlQuery findingsCheck(db);
      if (!findingsCheck.exec(QStringLiteral(
            "SELECT EXISTS(SELECT 1 FROM cache_validation_findings WHERE resolved_ms IS NULL)")))
      {
        if (errorMessage != nullptr)
          *errorMessage = findingsCheck.lastError().text();
        return false;
      }
      hasActiveFindings = !findingsCheck.next() || findingsCheck.value(0).toInt() != 0;
    }
    else if (!tableError.isEmpty())
    {
      if (errorMessage != nullptr)
        *errorMessage = tableError;
      return false;
    }
  }
  // GROUP BY makes every signature unique, so it can be the primary key.
  if (!exec(duplicateGroupsSummaryGroupsDdl()) || !exec(duplicateGroupsSummaryMetaDdl())
      || !exec(QStringLiteral(
        "CREATE TEMP TABLE group_summary_candidates("
        "candidate_hash BLOB,candidate_size INTEGER,candidate_media INTEGER,"
        "candidate_width INTEGER,candidate_height INTEGER,candidate_copies INTEGER,"
        "PRIMARY KEY(candidate_hash,candidate_size,candidate_media,candidate_width,candidate_height)) WITHOUT ROWID"))
      || !exec(duplicateGroupsSummaryCandidatesSql(summaryMode)))
    return false;
  finishPhase(QStringLiteral("step1"));
  const QString sql = QStringLiteral("INSERT INTO group_summary.groups ")
                      + duplicateGroupsAggregateSql(db, summaryMode, scopes, excludedScopes,
                                                    DuplicateGroupsAggregateSource::SummaryCandidates,
                                                    !hasActiveFindings);
  if (!query.prepare(sql))
  {
    if (errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return false;
  }
  if (!query.exec() || cancelled())
  {
    if (!cancelled() && errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return false;
  }
  finishPhase(QStringLiteral("step2"));
  // Each index repeats its sort's ORDER BY text, so a page walks it in order.
  // Build indexes sort 0 and the requesting sort upfront; loadDuplicateGroupsSummaryFromDatabase
  // creates any other requested sort index (1..7) and filtered (media_type, <sort>) indexes lazily.
  QList<int> indexedSorts{0};
  if (indexedSort > 0 && indexedSort <= 7)
    indexedSorts.append(indexedSort);
  for (const int sort : std::as_const(indexedSorts))
  {
    if (!exec(QStringLiteral("CREATE INDEX group_summary.groups_sort_%1 ON groups(").arg(sort)
              + duplicateGroupOrderByClause(sort) + QLatin1Char(')')))
      return false;
  }
  finishPhase(QStringLiteral("index"));
  // Compute exact Overview aggregates in one pass over group_summary.groups.
  // A null QString binds as NULL; an unavailable stamp stores '' and NULL.
  if (!query.prepare(
        QStringLiteral(
          "INSERT INTO group_summary.summary_meta("
          "cache_key,total_count,view_key,db_revision,schema_version,"
          "total_group_count,total_reclaimable_bytes,"
          "photo_group_count,photo_reclaimable_bytes,"
          "video_group_count,video_reclaimable_bytes,"
          "high_copy_group_count,high_copy_reclaimable_bytes) "
          "SELECT ?,COUNT(*),ifnull(?,''),?,?,")
        + summaryOverviewSelectColumnsSql() + QStringLiteral(" FROM group_summary.groups")))
  {
    if (errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return false;
  }
  query.addBindValue(cacheKey);
  query.addBindValue(stamp.viewKey);
  query.addBindValue(stamp.revision ? QVariant(*stamp.revision) : QVariant());
  query.addBindValue(kGroupsSummaryMetaSchemaVersion);
  if (!query.exec() || cancelled())
  {
    if (!cancelled() && errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return false;
  }
  finishPhase(QStringLiteral("meta"));
  if (!exec(QStringLiteral("DROP TABLE IF EXISTS temp.group_summary_candidates"))
      || !exec(QStringLiteral("DROP TABLE IF EXISTS temp.eligible_dirs")))
    return false;
  // No cancellation check after COMMIT: the committed summary is complete and
  // correctly keyed, and a false return would make the caller delete it.
  if (!query.exec(QStringLiteral("COMMIT")))
  {
    if (errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return false;
  }
  transaction = false;
  return true;
}

QVector<DatabaseManager::ResultsRevisionLink> DatabaseManager::readResultsRevisionLinks(
  const QSqlDatabase& db)
{
  QVector<ResultsRevisionLink> links;
  QSqlQuery query(db);
  if (!query.exec(QStringLiteral(
        "SELECT seq,base_revision,end_revision,group_keys FROM results_revision_log ORDER BY seq")))
    return {};
  while (query.next())
  {
    ResultsRevisionLink link;
    link.base = query.value(1).toLongLong();
    if (!query.isNull(2))
      link.end = query.value(2).toLongLong();
    // NULL means the writer could not name its groups; '' means it changed none.
    if (!query.isNull(3))
    {
      const QStringList keys = query.value(3).toString().split(QLatin1Char(' '), Qt::SkipEmptyParts);
      const bool valid = std::all_of(keys.cbegin(), keys.cend(), [](const QString& key) {
        return dedup::parseGroupKey(key).has_value();
      });
      if (valid)
        link.keys = keys;
    }
    links.push_back(std::move(link));
  }
  if (query.lastError().isValid())
    return {};
  return links;
}

std::optional<QStringList> DatabaseManager::chainResultsRevision(
  const qint64 stamp, const qint64 current, const QVector<ResultsRevisionLink>& links)
{
  // Tokens are random and never recur, so a link whose base is the token
  // reached so far proves nothing unlogged changed in between.
  qint64 reached = stamp;
  QSet<QString> changed;
  qsizetype steps = 0;
  while (reached != current)
  {
    const ResultsRevisionLink* next = nullptr;
    for (const ResultsRevisionLink& link : links)
    {
      if (link.base != reached)
        continue;
      if (!link.end)
        return std::nullopt;  // Unfinished: its writer may have changed anything.
      if (*link.end == reached)
        continue;  // Changed nothing.
      if (next != nullptr)
        return std::nullopt;  // Ambiguous.
      next = &link;
    }
    if (next == nullptr || !next->keys)
      return std::nullopt;  // A gap (an unlogged writer) or unknown keys.
    for (const QString& key : *next->keys)
      changed.insert(key);
    reached = *next->end;
    if (++steps > links.size() || changed.size() > kMaxSummaryPatchGroups)
      return std::nullopt;  // A cycle, or more groups than a patch may recompute.
  }
  QStringList keys(changed.cbegin(), changed.cend());
  keys.sort();
  return keys;
}

bool DatabaseManager::patchDuplicateGroupsSummaryInDatabase(
  const QSqlDatabase& db, const QString& manifestPath,
  const std::function<QString()>& baseCacheKey,
  const std::function<QString()>& snapshotCacheKey, const QStringList& groupKeys,
  const dedup::MediaMode /*mode*/, const QStringList& scopes, const QStringList& excludedScopes,
  QString* errorMessage, const std::atomic_bool* cancelToken, QStringList* phaseTimings,
  const std::function<GroupsSummaryStamp()>& durableStamp)
{
  constexpr dedup::MediaMode summaryMode = dedup::MediaMode::Both;
  QElapsedTimer elapsed;
  elapsed.start();
  const auto served = [&](const QString& phase) {
    if (phaseTimings != nullptr)
      phaseTimings->append(phase + QString::number(elapsed.elapsed()));
    return true;
  };
  const auto cancelled = [&]() { return cancelToken != nullptr && cancelToken->load(); };
  const auto fail = [&](const QString& message) {
    if (errorMessage != nullptr && !cancelled())
      *errorMessage = message;
    return false;
  };
  QVector<dedup::GroupSignature> signatures;
  signatures.reserve(groupKeys.size());
  for (const QString& key : groupKeys)
  {
    auto signature = dedup::parseGroupKey(key);
    if (!signature)
      return fail(QStringLiteral("The duplicate-group summary patch key is invalid."));
    signatures.push_back(std::move(*signature));
  }
  bool attached = false;
  bool transaction = false;
  QSqlQuery query(db);
  const auto exec = [&](const QString& sql) {
    if (cancelled())
      return false;
    if (query.exec(sql))
      return !cancelled();
    return fail(query.lastError().text());
  };
  // The rollback journal keeps an interrupted patch or adopt from leaving a
  // half-updated summary behind.
  const auto restore = qScopeGuard([&]() {
    query.finish();
    if (transaction)
      query.exec(QStringLiteral("ROLLBACK"));
    query.exec(QStringLiteral("DROP TABLE IF EXISTS temp.group_summary_patch"));
    if (attached)
      query.exec(QStringLiteral("DETACH DATABASE group_summary"));
    query.exec(QStringLiteral("PRAGMA query_only = ON"));
  });
  if (!exec(QStringLiteral("PRAGMA query_only = OFF")))
    return false;
  if (!query.prepare(QStringLiteral("ATTACH DATABASE ? AS group_summary")))
    return fail(query.lastError().text());
  query.addBindValue(manifestPath);
  if (!query.exec())
    return fail(query.lastError().text());
  attached = true;
  // The read-write attachment rolls back a hot journal on first access; FULL
  // keeps a re-stamped file durable for a later session.
  if (!exec(QStringLiteral("PRAGMA group_summary.journal_mode = DELETE"))
      || !exec(QStringLiteral("PRAGMA group_summary.synchronous = FULL"))
      || !exec(QStringLiteral("BEGIN")))
    return false;
  transaction = true;
  // The keys and the durable stamp describe the snapshot opened by this
  // transaction. A patch applies only to exactly the base view, with every
  // change since that base confined to the listed signatures (the caller's
  // contract).
  const QString nextKey = snapshotCacheKey();
  const QString baseKey = baseCacheKey && !groupKeys.isEmpty() ? baseCacheKey() : QString();
  const GroupsSummaryStamp stamp = durableStamp ? durableStamp() : GroupsSummaryStamp{};
  if (nextKey.isEmpty())
    return fail(QStringLiteral("The duplicate-group summary snapshot key is unavailable."));
  if (!exec(QStringLiteral(
        "SELECT schema_version,cache_key,view_key,db_revision,"
        "total_group_count,total_reclaimable_bytes,"
        "photo_group_count,photo_reclaimable_bytes,"
        "video_group_count,video_reclaimable_bytes,"
        "high_copy_group_count,high_copy_reclaimable_bytes "
        "FROM group_summary.summary_meta")))
    return false;
  if (!query.next())
    return fail(QStringLiteral("The duplicate-group summary has no metadata."));
  if (query.value(0).toInt() != kGroupsSummaryMetaSchemaVersion)
    return fail(QStringLiteral("The duplicate-group summary schema version is incompatible."));
  const QString storedKey = query.value(1).toString();
  const QString storedViewKey = query.value(2).toString();
  const std::optional<qint64> storedRevision =
    query.isNull(3) ? std::nullopt : std::optional<qint64>(query.value(3).toLongLong());
  if (query.next())
    return fail(QStringLiteral("The duplicate-group summary metadata is ambiguous."));
  query.finish();
  // Logged links from the stored token to this snapshot's token name every
  // group of this view changed since the stamp (an empty list when equal).
  const std::optional<QStringList> chain =
    storedRevision && stamp.revision && !storedViewKey.isEmpty() && storedViewKey == stamp.viewKey
      ? chainResultsRevision(*storedRevision, *stamp.revision, stamp.links)
      : std::nullopt;
  const bool inSession = !baseKey.isEmpty() && storedKey == baseKey;
  if (!inSession && !chain)
    return fail(QStringLiteral("The duplicate-group summary matches neither the patch base nor the results revision."));
  if (!inSession)
    signatures.clear();
  if (chain)
  {
    for (const QString& key : *chain)
    {
      auto signature = dedup::parseGroupKey(key);
      if (!signature)
        return fail(QStringLiteral("The duplicate-group summary patch key is invalid."));
      signatures.push_back(std::move(*signature));
    }
  }
  SummaryOverviewAggregates removedAgg;
  SummaryOverviewAggregates addedAgg;
  if (!signatures.isEmpty())
  {
    if (!exec(QStringLiteral(
          "CREATE TEMP TABLE group_summary_patch("
          "candidate_hash BLOB,candidate_size INTEGER,candidate_media INTEGER,"
          "candidate_width INTEGER,candidate_height INTEGER,"
          "PRIMARY KEY(candidate_hash,candidate_size,candidate_media,candidate_width,candidate_height)) WITHOUT ROWID")))
      return false;
    if (!query.prepare(QStringLiteral(
          "INSERT OR IGNORE INTO temp.group_summary_patch VALUES(?,?,?,?,?)")))
      return fail(query.lastError().text());
    for (const auto& signature : std::as_const(signatures))
    {
      query.bindValue(0, signature.hash);
      query.bindValue(1, signature.sizeBytes);
      query.bindValue(2, signature.mediaType);
      query.bindValue(3, signature.width);
      query.bindValue(4, signature.height);
      if (!query.exec() || cancelled())
        return fail(query.lastError().text());
    }
    const QString patchSubsetAggSql =
      QStringLiteral("SELECT ") + summaryOverviewSelectColumnsSql()
      + QStringLiteral(
        " FROM group_summary.groups WHERE (hash,size_bytes,media_type,width,height) IN "
        "(SELECT candidate_hash,candidate_size,candidate_media,candidate_width,candidate_height "
        "FROM temp.group_summary_patch)");
    if (!exec(patchSubsetAggSql) || !readSummaryOverviewAggregates(query, &removedAgg))
      return fail(QStringLiteral("The duplicate-group summary pre-patch aggregates could not be read."));
    query.finish();
    if (!exec(QStringLiteral(
          "DELETE FROM group_summary.groups WHERE (hash,size_bytes,media_type,width,height) IN "
          "(SELECT candidate_hash,candidate_size,candidate_media,candidate_width,candidate_height "
          "FROM temp.group_summary_patch)")))
      return false;
    const auto scopeFilter = dedup::buildScopeLikeFilter(scopes);
    const auto excludedFilter = dedup::buildScopeLikeFilter(excludedScopes);
    if (!query.prepare(QStringLiteral("INSERT INTO group_summary.groups ")
                       + duplicateGroupsAggregateSql(
                         db, summaryMode, scopes, excludedScopes,
                         DuplicateGroupsAggregateSource::SummaryPatchSignatures)))
      return fail(query.lastError().text());
    for (const QString& value : scopeFilter.values)
      query.addBindValue(value);
    for (const QString& value : excludedFilter.values)
      query.addBindValue(value);
    if (!query.exec() || cancelled())
      return fail(query.lastError().text());
    query.finish();
    if (!exec(patchSubsetAggSql) || !readSummaryOverviewAggregates(query, &addedAgg))
      return fail(QStringLiteral("The duplicate-group summary post-patch aggregates could not be read."));
    query.finish();
    if (!exec(QStringLiteral("DROP TABLE temp.group_summary_patch")))
      return false;
  }
  // Signatures are the primary key, so these two statements are the only
  // changes to the row count and Overview aggregates. The durable stamp
  // advances only along a logged chain; a change proven only against this
  // session's base clears it, so the file can no longer be adopted.
  if (!query.prepare(QStringLiteral(
        "UPDATE group_summary.summary_meta SET "
        "cache_key=?,"
        "total_count=MAX(0,total_count-?+?),"
        "db_revision=?,"
        "total_group_count=MAX(0,total_group_count-?+?),"
        "total_reclaimable_bytes=MAX(0,total_reclaimable_bytes-?+?),"
        "photo_group_count=MAX(0,photo_group_count-?+?),"
        "photo_reclaimable_bytes=MAX(0,photo_reclaimable_bytes-?+?),"
        "video_group_count=MAX(0,video_group_count-?+?),"
        "video_reclaimable_bytes=MAX(0,video_reclaimable_bytes-?+?),"
        "high_copy_group_count=MAX(0,high_copy_group_count-?+?),"
        "high_copy_reclaimable_bytes=MAX(0,high_copy_reclaimable_bytes-?+?)")))
    return fail(query.lastError().text());
  int bind = 0;
  query.bindValue(bind++, nextKey);
  query.bindValue(bind++, removedAgg.totalGroupCount);
  query.bindValue(bind++, addedAgg.totalGroupCount);
  query.bindValue(bind++, chain ? QVariant(*stamp.revision) : QVariant(QMetaType::fromType<qlonglong>()));
  query.bindValue(bind++, removedAgg.totalGroupCount);
  query.bindValue(bind++, addedAgg.totalGroupCount);
  query.bindValue(bind++, removedAgg.totalReclaimableBytes);
  query.bindValue(bind++, addedAgg.totalReclaimableBytes);
  query.bindValue(bind++, removedAgg.photoGroupCount);
  query.bindValue(bind++, addedAgg.photoGroupCount);
  query.bindValue(bind++, removedAgg.photoReclaimableBytes);
  query.bindValue(bind++, addedAgg.photoReclaimableBytes);
  query.bindValue(bind++, removedAgg.videoGroupCount);
  query.bindValue(bind++, addedAgg.videoGroupCount);
  query.bindValue(bind++, removedAgg.videoReclaimableBytes);
  query.bindValue(bind++, addedAgg.videoReclaimableBytes);
  query.bindValue(bind++, removedAgg.highCopyGroupCount);
  query.bindValue(bind++, addedAgg.highCopyGroupCount);
  query.bindValue(bind++, removedAgg.highCopyReclaimableBytes);
  query.bindValue(bind++, addedAgg.highCopyReclaimableBytes);
  if (!query.exec() || cancelled())
    return fail(query.lastError().text());
  // No cancellation check after COMMIT: once committed, the summary carries the
  // new key and callers must be told so.
  if (!query.exec(QStringLiteral("COMMIT")))
    return fail(query.lastError().text());
  transaction = false;
  return served(inSession ? QStringLiteral("patch=") : QStringLiteral("adopt="));
}

QVector<dedup::DuplicateGroup> DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
  const QSqlDatabase& db, const int maxGroups, const int offsetGroups, const int groupSort,
  QString* errorMessage, const std::atomic_bool* cancelToken,
  const int minimumCopies, qint64* matchingGroupCount,
  const dedup::MediaMode mode, const QString& searchQuery)
{
  QVector<dedup::DuplicateGroup> groups;
  if (matchingGroupCount != nullptr)
    *matchingGroupCount = 0;
  if (minimumCopies < 2)
  {
    if (errorMessage != nullptr)
      *errorMessage = QStringLiteral("The minimum duplicate copy count is invalid.");
    return groups;
  }
  const auto cancelled = [&]() { return cancelToken != nullptr && cancelToken->load(); };
  if (cancelled())
    return groups;

  const SamplePathSearchFilter searchFilter = buildSamplePathSearchFilter(searchQuery);
  const bool filterMedia = mode == dedup::MediaMode::Photos || mode == dedup::MediaMode::Videos;
  const bool filterCopies = minimumCopies > 2;
  const bool filterSearch = searchFilter.active;
  const bool anyFilter = filterMedia || filterCopies || filterSearch;
  const int mediaTypeValue =
    mode == dedup::MediaMode::Photos ? static_cast<int>(dedup::MediaType::Photo)
                                     : static_cast<int>(dedup::MediaType::Video);

  QStringList whereClauses;
  if (filterMedia)
    whereClauses.push_back(QStringLiteral("media_type = ?"));
  if (filterCopies)
    whereClauses.push_back(QStringLiteral("copies >= ?"));
  if (filterSearch)
    whereClauses.push_back(searchFilter.predicate);
  const QString whereSql =
    whereClauses.isEmpty() ? QString() : QStringLiteral("WHERE ") + whereClauses.join(QStringLiteral(" AND ")) + QLatin1Char(' ');

  const auto bindFilters = [&](QSqlQuery& q) {
    if (filterMedia)
      q.addBindValue(mediaTypeValue);
    if (filterCopies)
      q.addBindValue(minimumCopies);
    if (filterSearch)
      q.addBindValue(searchFilter.pattern);
  };

  // Every summary row has copies >= 2 (HAVING COUNT(*) > 1): without a copies
  // threshold or search query, summary_meta already holds the exact count for
  // Both, Photos, and Videos in O(1).
  // For filtered queries that cannot use the sort-0 copies index range scan
  // (any search filter, or a copies filter on a non-0 sort), compute the exact
  // total via COUNT(*) OVER() in the page query so we scan groups once instead
  // of twice. Keep the separate COUNT(*) when maxGroups == 0, when sort == 0
  // with copies-only (which serves both COUNT(*) and LIMIT/OFFSET from
  // groups[_media]_sort_0 without materializing the matching set), or as a
  // rare fallback when an out-of-range OFFSET returns 0 rows.
  const bool useWindowCount =
    matchingGroupCount != nullptr
    && maxGroups != 0
    && (filterSearch || (filterCopies && groupSort != 0));
  const auto runFilteredCount = [&]() -> bool {
    QSqlQuery count(db);
    if (!count.prepare(QStringLiteral("SELECT COUNT(*) FROM groups ") + whereSql))
    {
      if (errorMessage != nullptr)
        *errorMessage = count.lastError().text();
      return false;
    }
    bindFilters(count);
    if (!count.exec() || !count.next())
    {
      if (errorMessage != nullptr)
        *errorMessage = count.lastError().text();
      return false;
    }
    *matchingGroupCount = count.value(0).toLongLong();
    return true;
  };

  if (matchingGroupCount != nullptr && !useWindowCount)
  {
    if (!filterCopies && !filterSearch)
    {
      QSqlQuery count(db);
      const QString metaCountSql =
        mode == dedup::MediaMode::Photos
          ? QStringLiteral("SELECT photo_group_count FROM summary_meta")
          : mode == dedup::MediaMode::Videos
              ? QStringLiteral("SELECT video_group_count FROM summary_meta")
              : QStringLiteral("SELECT total_count FROM summary_meta");
      if (!count.prepare(metaCountSql) || !count.exec() || !count.next())
      {
        if (errorMessage != nullptr)
          *errorMessage = count.lastError().text();
        return groups;
      }
      *matchingGroupCount = count.value(0).toLongLong();
    }
    else
    {
      if (maxGroups != 0)
        ensureDuplicateGroupsSummarySortIndex(db, groupSort, mode, cancelToken);
      if (cancelled())
        return groups;
      if (!runFilteredCount())
        return groups;
    }
  }
  if (maxGroups == 0 || cancelled())
    return groups;
  ensureDuplicateGroupsSummarySortIndex(db, groupSort, mode, cancelToken);
  if (cancelled())
    return groups;
  QSqlQuery query(db);
  query.setForwardOnly(true);
  QString sql = useWindowCount
    ? QStringLiteral(
        "SELECT hash,size_bytes,media_type,width,height,copies,total_size,oldest_touch,newest_touch,"
        "sample_path,contains_partial,COUNT(*) OVER() FROM groups ")
    : QStringLiteral(
        "SELECT hash,size_bytes,media_type,width,height,copies,total_size,oldest_touch,newest_touch,"
        "sample_path,contains_partial FROM groups ");
  sql += (anyFilter ? whereSql : QString()) + QStringLiteral("ORDER BY ")
    + duplicateGroupOrderByClause(groupSort);
  if (maxGroups > 0)
    sql += QStringLiteral(" LIMIT ? OFFSET ?");
  if (!query.prepare(sql))
  {
    if (errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return groups;
  }
  if (anyFilter)
    bindFilters(query);
  if (maxGroups > 0)
  {
    query.addBindValue(maxGroups);
    query.addBindValue(qMax(0, offsetGroups));
  }
  if (!query.exec())
  {
    if (errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return groups;
  }
  bool observedWindowCount = false;
  while (query.next())
  {
    if (cancelled())
      return {};
    if (useWindowCount && !observedWindowCount)
    {
      *matchingGroupCount = query.value(11).toLongLong();
      observedWindowCount = true;
    }
    if (auto group = duplicateGroupFromQuery(query))
      groups.push_back(std::move(*group));
  }
  if (query.lastError().isValid())
  {
    if (errorMessage != nullptr)
      *errorMessage = query.lastError().text();
    return groups;
  }
  if (useWindowCount && !observedWindowCount && maxGroups > 0 && offsetGroups > 0 && !cancelled())
  {
    // An out-of-range OFFSET returns 0 window rows; resolve exact count only in this rare case.
    static_cast<void>(runFilteredCount());
  }
  return groups;
}

QVector<dedup::DuplicateFile> DatabaseManager::loadFilesForGroupFromDatabase(
  const QSqlDatabase& db,
  const dedup::DuplicateGroup& group,
  const QStringList& scopes,
  const QStringList& excludedScopes,
  int maxFiles,
  QString* errorMessage,
  const std::atomic_bool* cancelToken)
{
  QVector<dedup::DuplicateFile> files;
  if (maxFiles == 0)
  {
    return files;
  }
  if (maxFiles > 0)
  {
    files.reserve(qMin(maxFiles, 4096));
  }
  const bool completed = streamFilesForGroupFromDatabase(
    db,
    group,
    scopes,
    excludedScopes,
    256,
    [&](QVector<dedup::DuplicateFile>&& batch) {
      const qsizetype remaining = maxFiles > 0 ? maxFiles - files.size() : batch.size();
      if (maxFiles > 0 && remaining <= 0)
      {
        return false;
      }
      if (maxFiles > 0 && batch.size() > remaining)
      {
        batch.resize(remaining);
      }
      files += std::move(batch);
      return maxFiles < 0 || files.size() < maxFiles;
    },
    errorMessage,
    cancelToken,
    maxFiles);
  if (!completed)
  {
    files.clear();
  }
  return files;
}

bool DatabaseManager::streamFilesForGroupFromDatabase(
  const QSqlDatabase& db,
  const dedup::DuplicateGroup& group,
  const QStringList& scopes,
  const QStringList& excludedScopes,
  const int batchSize,
  const DuplicateFileBatchConsumer& consumer,
  QString* errorMessage,
  const std::atomic_bool* cancelToken,
  const int maxFiles)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  const auto cancellationRequested = [&]() {
    return cancelToken != nullptr && cancelToken->load(std::memory_order_acquire);
  };
  if (cancellationRequested())
  {
    return false;
  }
  const auto hash = sha256DigestForDatabase(group.hashHex);
  if (
    batchSize <= 0 || !consumer || !hash
    || !isValidMediaTypeValue(static_cast<int>(group.mediaType)))
  {
    if (errorMessage != nullptr && batchSize <= 0)
    {
      *errorMessage = QStringLiteral("Duplicate-file stream batch size must be positive.");
    }
    return batchSize > 0;
  }

  const QString duplicatePathIndexName = dedup::activePublicationIndexName(
    db, QStringLiteral("idx_files_group_active"), errorMessage);
  if (duplicatePathIndexName.isEmpty())
  {
    return false;
  }

  const dedup::ScopeLikeFilter scopeFilter = dedup::buildScopeLikeFilter(scopes, u"dir.dir_path");
  const dedup::ScopeLikeFilter excludedScopeFilter =
    dedup::buildScopeLikeFilter(excludedScopes, u"dir.dir_path");
  QSqlQuery query(db);
  query.setForwardOnly(true);
  QString sql = QStringLiteral(
    "SELECT dir.dir_path || files.leaf_name, files.size_bytes, files.width, files.height, "
    "files.created_ms, files.modified_ms, files.accessed_ms, files.media_type, "
    "CASE WHEN (files.discovery_session_id > 0 AND files.discovery_session_id IN ("
    "SELECT id FROM scan_discovery_sessions WHERE coverage_state = 0"
    ")) OR (files.discovery_session_id = 0 AND files.last_seen_run IN ("
    "SELECT id FROM scan_runs WHERE finished_ms > 0 AND is_partial = 1"
    ")) THEN 1 ELSE 0 END AS belongs_to_partial "
    "FROM files AS files INDEXED BY %1 "
    "CROSS JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
    "WHERE files.hash = ? AND ")
    .arg(duplicatePathIndexName)
    + validHashWhereClause() + QStringLiteral(
    " AND files.size_bytes = ? AND files.media_type = ? "
    "AND files.width = ? AND files.height = ? AND ");
  sql += validPathIdentityWhereClause();
  sql += QStringLiteral(" AND ") + intrinsicProtectedPathSqlClause(filePathSqlExpr());
  sql += QStringLiteral(" AND ");
  sql += completedRunWhereClause();
  const QString cacheValidationFilter = cacheValidationActiveWhereClause(db);
  if (!cacheValidationFilter.isEmpty())
  {
    sql += QStringLiteral(" AND ");
    sql += cacheValidationFilter;
  }
  if (!scopeFilter.clause.isEmpty())
  {
    sql += QStringLiteral(" AND ");
    sql += scopeFilter.clause;
  }
  if (!excludedScopeFilter.clause.isEmpty())
  {
    sql += QStringLiteral(" AND NOT (");
    sql += excludedScopeFilter.clause;
    sql += QLatin1Char(')');
  }
  sql += QStringLiteral(" ORDER BY dir.dir_path || files.leaf_name ASC");
  if (maxFiles > 0)
  {
    sql += QStringLiteral(" LIMIT ?");
  }

  if (!query.prepare(sql))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return false;
  }
  int bindIndex = 0;
  query.bindValue(bindIndex++, *hash);
  query.bindValue(bindIndex++, group.sizeBytes);
  query.bindValue(bindIndex++, static_cast<int>(group.mediaType));
  query.bindValue(bindIndex++, group.width);
  query.bindValue(bindIndex++, group.height);
  for (const QString& value : scopeFilter.values)
  {
    query.bindValue(bindIndex++, value);
  }
  for (const QString& value : excludedScopeFilter.values)
  {
    query.bindValue(bindIndex++, value);
  }
  if (maxFiles > 0)
  {
    query.bindValue(bindIndex++, maxFiles);
  }
  if (!query.exec())
  {
    if (errorMessage != nullptr && !cancellationRequested())
    {
      *errorMessage = query.lastError().text();
    }
    return false;
  }

  QVector<dedup::DuplicateFile> batch;
  batch.reserve(qMin(batchSize, 4096));
  while (query.next())
  {
    if (cancellationRequested())
    {
      query.finish();
      return false;
    }
    dedup::DuplicateFile file;
    file.path = query.value(0).toString();
    file.sizeBytes = query.value(1).toLongLong();
    file.width = query.value(2).toInt();
    file.height = query.value(3).toInt();
    file.createdMs = query.value(4).toLongLong();
    file.modifiedMs = query.value(5).toLongLong();
    file.accessedMs = query.value(6).toLongLong();
    file.oldestMs = dedup::minPositive3(file.createdMs, file.modifiedMs, file.accessedMs);
    file.newestMs = dedup::max3(file.createdMs, file.modifiedMs, file.accessedMs);
    file.mediaType = static_cast<dedup::MediaType>(query.value(7).toInt());
    file.belongsToPartialResult = query.value(8).toInt() != 0;
    batch.push_back(std::move(file));
    if (batch.size() >= batchSize)
    {
      if (!consumer(std::move(batch)))
      {
        query.finish();
        return !cancellationRequested();
      }
      batch.clear();
      batch.reserve(qMin(batchSize, 4096));
    }
  }
  // next() returning false is also how Qt reports a navigation/fetch error.
  // A short prefix must never become an authoritative smaller duplicate group.
  if (cancellationRequested())
  {
    return false;
  }
  if (query.lastError().isValid())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
      if (errorMessage->isEmpty())
      {
        *errorMessage = QStringLiteral("The duplicate-file query failed while reading its results.");
      }
    }
    return false;
  }
  if (!batch.isEmpty() && !consumer(std::move(batch)))
  {
    return !cancellationRequested();
  }
  return !cancellationRequested();
}

QStringList DatabaseManager::validateTrashCandidatesFromDatabase(
  const QSqlDatabase& db, const QStringList& paths, const std::atomic_bool* cancelToken)
{
  QStringList unsafePaths;
  if (paths.isEmpty())
  {
    return unsafePaths;
  }
  const auto cancellationRequested = [cancelToken]() noexcept {
    return cancelToken != nullptr && cancelToken->load(std::memory_order_acquire);
  };
  if (cancellationRequested())
  {
    return paths;
  }

  QSet<QByteArray> seen;
  QVector<QByteArray> candidatePathKeys;
  QVector<dedup::SplitCanonicalFilePath> candidateSplitPaths;
  QStringList candidatePaths;
  candidatePathKeys.reserve(paths.size());
  candidateSplitPaths.reserve(paths.size());
  candidatePaths.reserve(paths.size());
  QHash<QByteArray, QString> candidatePathByPathKey;
  candidatePathByPathKey.reserve(paths.size());
  for (const QString& path : paths)
  {
    const auto split = dedup::splitCanonicalFilePath(QStringView(path));
    if (!split)
    {
      unsafePaths.push_back(path);
      continue;
    }
    const QByteArray pathKey = dedup::composeBinaryPathKey(split->dirKey, split->leafName);
    if (pathKey.isEmpty())
    {
      unsafePaths.push_back(path);
      continue;
    }
    if (seen.contains(pathKey))
    {
      continue;
    }
    seen.insert(pathKey);
    candidatePathKeys.push_back(pathKey);
    candidateSplitPaths.push_back(*split);
    candidatePaths.push_back(path);
    candidatePathByPathKey.insert(pathKey, path);
  }

  struct CandidateInfo
  {
    QString path;
    QString groupKey;
    int copies = 0;
  };
  struct CandidateSignature
  {
    QByteArray hash;
    QString hashHex;
    qint64 sizeBytes = 0;
    int mediaType = 0;
    int width = -1;
    int height = -1;
  };

  QVector<CandidateInfo> candidates;
  candidates.reserve(paths.size());
  QHash<QString, int> selectedCopiesByGroupKey;
  QHash<QString, int> totalCopiesByGroupKey;
  QHash<QString, CandidateSignature> signaturesByGroupKey;
  const QString cacheValidationFilter = cacheValidationActiveWhereClause(db);

  constexpr qsizetype kTrashValidationPathKeyBatchSize = 256;
  for (qsizetype batchStart = 0; batchStart < candidateSplitPaths.size();
       batchStart += kTrashValidationPathKeyBatchSize)
  {
    if (cancellationRequested())
    {
      return paths;
    }
    const int batchCount = static_cast<int>(
      qMin(kTrashValidationPathKeyBatchSize, candidateSplitPaths.size() - batchStart));
    QSqlQuery fileInfoQuery(db);
    if (!fileInfoQuery.prepare(trashCandidateFileInfoSql(batchCount, cacheValidationFilter)))
    {
      return paths;
    }
    int bindOffset = 0;
    for (int offset = 0; offset < batchCount; ++offset)
    {
      const auto& split = candidateSplitPaths.at(batchStart + offset);
      fileInfoQuery.bindValue(bindOffset++, split.dirKey);
      fileInfoQuery.bindValue(bindOffset++, split.leafName);
    }
    if (!fileInfoQuery.exec())
    {
      fileInfoQuery.finish();
      return paths;
    }

    while (fileInfoQuery.next())
    {
      const QByteArray pathKey = dedup::composeBinaryPathKey(
        fileInfoQuery.value(1).toByteArray(), fileInfoQuery.value(2).toString());
      const QString path = candidatePathByPathKey.value(pathKey);
      if (path.isEmpty())
      {
        continue;
      }
      const auto hashHexValue = sha256HexFromDatabaseValue(fileInfoQuery.value(3));
      const QByteArray hash = fileInfoQuery.value(3).toByteArray();
      const qint64 sizeBytes = fileInfoQuery.value(4).toLongLong();
      const int mediaType = fileInfoQuery.value(5).toInt();
      const int width = fileInfoQuery.value(6).toInt();
      const int height = fileInfoQuery.value(7).toInt();
      if (!hashHexValue || !isValidMediaTypeValue(mediaType))
      {
        unsafePaths.push_back(path);
        candidatePathByPathKey.remove(pathKey);
        continue;
      }
      const QString hashHex = *hashHexValue;
      const QString groupKey = dedup::buildGroupKey(
        hashHex, sizeBytes, static_cast<dedup::MediaType>(mediaType), width, height);
      selectedCopiesByGroupKey[groupKey] += 1;
      signaturesByGroupKey.insert(
        groupKey, CandidateSignature{hash, hashHex, sizeBytes, mediaType, width, height});
      candidates.push_back({path, groupKey, 0});
      candidatePathByPathKey.remove(pathKey);
    }
    fileInfoQuery.finish();
  }

  for (const QByteArray& pathKey : candidatePathKeys)
  {
    const QString missingPath = candidatePathByPathKey.value(pathKey);
    if (!missingPath.isEmpty())
    {
      unsafePaths.push_back(missingPath);
    }
  }

  constexpr qsizetype kTrashValidationSignatureBatchSize = 128;
  // Keys come from QHash<groupKey, CandidateSignature>, guaranteeing unique
  // signatures in target_signatures so COUNT(*) never double-counts a group.
  const QStringList groupKeys = signaturesByGroupKey.keys();
  for (qsizetype batchStart = 0; batchStart < groupKeys.size();
       batchStart += kTrashValidationSignatureBatchSize)
  {
    if (cancellationRequested())
    {
      return paths;
    }
    const int batchCount =
      static_cast<int>(qMin(kTrashValidationSignatureBatchSize, groupKeys.size() - batchStart));
    QSqlQuery duplicateCountQuery(db);
    if (!duplicateCountQuery.prepare(
          trashCandidateGroupCountSql(batchCount, cacheValidationFilter)))
    {
      return paths;
    }
    int bindIndex = 0;
    for (int offset = 0; offset < batchCount; ++offset)
    {
      const CandidateSignature signature =
        signaturesByGroupKey.value(groupKeys.at(batchStart + offset));
      duplicateCountQuery.bindValue(bindIndex++, signature.hash);
      duplicateCountQuery.bindValue(bindIndex++, signature.sizeBytes);
      duplicateCountQuery.bindValue(bindIndex++, signature.mediaType);
      duplicateCountQuery.bindValue(bindIndex++, signature.width);
      duplicateCountQuery.bindValue(bindIndex++, signature.height);
    }
    if (!duplicateCountQuery.exec())
    {
      duplicateCountQuery.finish();
      return paths;
    }

    while (duplicateCountQuery.next())
    {
      const auto hashHex = sha256HexFromDatabaseValue(duplicateCountQuery.value(0));
      if (!hashHex)
      {
        continue;
      }
      const qint64 sizeBytes = duplicateCountQuery.value(1).toLongLong();
      const int mediaType = duplicateCountQuery.value(2).toInt();
      const int width = duplicateCountQuery.value(3).toInt();
      const int height = duplicateCountQuery.value(4).toInt();
      const int copies = duplicateCountQuery.value(5).toInt();
      const QString groupKey = dedup::buildGroupKey(
        *hashHex, sizeBytes, static_cast<dedup::MediaType>(mediaType), width, height);
      totalCopiesByGroupKey.insert(groupKey, copies);
    }
    duplicateCountQuery.finish();
  }

  for (CandidateInfo& candidate : candidates)
  {
    candidate.copies = totalCopiesByGroupKey.value(candidate.groupKey, 0);
  }

  for (const CandidateInfo& candidate : candidates)
  {
    if (
      candidate.copies <= 1
      || selectedCopiesByGroupKey.value(candidate.groupKey) >= candidate.copies)
    {
      unsafePaths.push_back(candidate.path);
    }
  }

  return unsafePaths;
}

bool DatabaseManager::deleteFilesUnderScopesChunkFromDatabase(
  QSqlDatabase& db,
  const QStringList& scopes,
  const int maxRows,
  int* deletedRows,
  bool* moreRemaining,
  QString* errorMessage,
  const std::atomic_bool* cancelToken)
{
  if (deletedRows != nullptr)
  {
    *deletedRows = 0;
  }
  if (moreRemaining != nullptr)
  {
    *moreRemaining = false;
  }
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (scopes.isEmpty() || maxRows <= 0)
  {
    return true;
  }
  if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
  {
    return false;
  }
  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return false;
  }

  const dedup::ScopeLikeFilter scopeFilter =
    dedup::buildScopeLikeFilter(scopes, u"dir.dir_path");
  if (scopeFilter.clause.isEmpty())
  {
    return true;
  }
  if (!db.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    return false;
  }
  QSqlQuery query(db);
  if (!query.prepare(
        QStringLiteral(
          "DELETE FROM files WHERE file_id IN ("
          "SELECT files.file_id FROM files "
          "JOIN file_directories AS dir ON dir.dir_id = files.dir_id WHERE ")
        + scopeFilter.clause + QStringLiteral(" ORDER BY files.file_id LIMIT ?)")))
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    db.rollback();
    return false;
  }
  int bindIndex = 0;
  for (const QString& value : scopeFilter.values)
  {
    query.bindValue(bindIndex++, value);
  }
  query.bindValue(bindIndex, maxRows);
  if (!query.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    db.rollback();
    return false;
  }
  const int affectedRows = qMax(0, query.numRowsAffected());
  if (cancelToken != nullptr && cancelToken->load(std::memory_order_acquire))
  {
    db.rollback();
    return false;
  }
  if (!db.commit())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    db.rollback();
    return false;
  }
  if (deletedRows != nullptr)
  {
    *deletedRows = affectedRows;
  }
  if (moreRemaining != nullptr)
  {
    *moreRemaining = affectedRows >= maxRows;
  }
  return true;
}

bool DatabaseManager::deleteFilesByPathFromDatabase(
  QSqlDatabase& db,
  const QStringList& paths,
  QString* errorMessage,
  const std::atomic_bool* cancelToken,
  const bool manageTransaction,
  QStringList* deletedGroupKeys)
{
  if (deletedGroupKeys != nullptr)
  {
    deletedGroupKeys->clear();
  }
  if (paths.isEmpty())
  {
    return true;
  }

  auto cancellationRequested = [&]() { return cancelToken != nullptr && cancelToken->load(); };
  auto cancelDelete = [&]() -> bool {
    if (errorMessage != nullptr)
    {
      errorMessage->clear();
    }
    return false;
  };
  if (cancellationRequested())
  {
    return cancelDelete();
  }

  QVector<QByteArray> pathKeys;
  pathKeys.reserve(paths.size());
  QSet<QByteArray> seen;
  seen.reserve(paths.size());
  for (const QString& path : paths)
  {
    if (cancellationRequested())
    {
      return cancelDelete();
    }
    const auto pathKey = dedup::binaryPathKeyForDatabase(QStringView(path));
    if (!pathKey || pathKey->isEmpty() || seen.contains(*pathKey))
    {
      continue;
    }
    seen.insert(*pathKey);
    pathKeys.push_back(*pathKey);
  }
  if (pathKeys.isEmpty())
  {
    return true;
  }

  if (manageTransaction && !db.transaction())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    return false;
  }

  // Invariant: Recycle Bin prunes (this function) and cache-validation
  // publications (applyCacheValidationResultToDatabase) are the only writers
  // that log a results revision link, and only inside the transaction they
  // opened on this connection, with no covered write after the link is
  // finished. Malformed-row and intrinsic prunes, scans, directory prunes, and
  // Trash recovery are never linked: they break the chain, so summaries rebuild.
  std::optional<qint64> linkSeq;
  if (manageTransaction && deletedGroupKeys != nullptr)
  {
    if (!beginResultsRevisionLink(db, &linkSeq, errorMessage))
    {
      db.rollback();
      return false;
    }
  }

  constexpr qsizetype kDeleteFilesChunkSize = 128;
  QSet<QString> capturedGroupKeys;
  bool groupKeyCaptureComplete = true;
  for (qsizetype offset = 0; offset < pathKeys.size(); offset += kDeleteFilesChunkSize)
  {
    if (cancellationRequested())
    {
      if (manageTransaction)
      {
        db.rollback();
      }
      return cancelDelete();
    }

    const qsizetype chunkEnd = qMin(offset + kDeleteFilesChunkSize, pathKeys.size());
    QVector<dedup::SplitBinaryPathKey> chunkPairs;
    chunkPairs.reserve(chunkEnd - offset);
    for (qsizetype keyIndex = offset; keyIndex < chunkEnd; ++keyIndex)
    {
      if (const auto splitKey = dedup::splitBinaryPathKey(pathKeys.at(keyIndex)))
      {
        chunkPairs.push_back(*splitKey);
      }
    }
    if (chunkPairs.isEmpty())
    {
      continue;
    }

    const auto bindChunk = [&](QSqlQuery& query) {
      int index = 0;
      for (const auto& pair : std::as_const(chunkPairs))
      {
        query.bindValue(index++, pair.dirKey);
        query.bindValue(index++, pair.leafName);
      }
    };
    const bool captureKeys = deletedGroupKeys != nullptr && groupKeyCaptureComplete;
    QSqlQuery deleteQuery(db);
    deleteQuery.setForwardOnly(true);
    if (!deleteQuery.prepare(
          deleteFilesByPathKeySql(static_cast<int>(chunkPairs.size()), captureKeys)))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = deleteQuery.lastError().text();
      }
      if (manageTransaction)
      {
        db.rollback();
      }
      return false;
    }
    bindChunk(deleteQuery);
    if (!deleteQuery.exec())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = deleteQuery.lastError().text();
      }
      if (manageTransaction)
      {
        db.rollback();
      }
      return false;
    }
    while (captureKeys && deleteQuery.next())
    {
      const auto hashHex = sha256HexFromDatabaseValue(deleteQuery.value(0));
      const int mediaType = deleteQuery.value(2).toInt();
      if (!hashHex || !isValidMediaTypeValue(mediaType))
        continue;
      capturedGroupKeys.insert(dedup::buildGroupKey(
        *hashHex, deleteQuery.value(1).toLongLong(), static_cast<dedup::MediaType>(mediaType),
        deleteQuery.value(3).toInt(), deleteQuery.value(4).toInt()));
    }
    if (deleteQuery.lastError().isValid())
    {
      // With RETURNING, a stepping error is a failed DELETE, not a capture gap.
      if (errorMessage != nullptr)
      {
        *errorMessage = deleteQuery.lastError().text();
      }
      if (manageTransaction)
      {
        db.rollback();
      }
      return false;
    }
    deleteQuery.finish();

    if (cancellationRequested())
    {
      if (manageTransaction)
      {
        db.rollback();
      }
      return cancelDelete();
    }
  }

  if (cancellationRequested())
  {
    if (manageTransaction)
    {
      db.rollback();
    }
    return cancelDelete();
  }

  if (linkSeq)
  {
    const QStringList linkedKeys(capturedGroupKeys.cbegin(), capturedGroupKeys.cend());
    if (!finishResultsRevisionLink(db, *linkSeq, linkedKeys, groupKeyCaptureComplete, errorMessage))
    {
      db.rollback();
      return false;
    }
  }

  if (manageTransaction && !db.commit())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = db.lastError().text();
    }
    db.rollback();
    return false;
  }

  if (deletedGroupKeys != nullptr && groupKeyCaptureComplete)
  {
    *deletedGroupKeys = QStringList(capturedGroupKeys.cbegin(), capturedGroupKeys.cend());
  }
  return true;
}

namespace dedup::db_internal {

bool beginResultsRevisionLink(
  QSqlDatabase& db, std::optional<qint64>* linkSeq, QString* errorMessage)
{
  if (linkSeq != nullptr)
  {
    linkSeq->reset();
  }
  // The transaction's first write, so it reads the newest token under the write lock.
  QSqlQuery linkBegin(db);
  if (!linkBegin.prepare(QStringLiteral(
        "INSERT INTO results_revision_log(base_revision) "
        "SELECT revision FROM results_revision WHERE id=1 RETURNING seq")))
  {
    // A failed prepare means no log table: log nothing, which breaks every chain.
    return true;
  }
  if (!linkBegin.exec())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = linkBegin.lastError().text();
    }
    return false;
  }
  if (linkBegin.next() && linkSeq != nullptr)
  {
    *linkSeq = linkBegin.value(0).toLongLong();
  }
  if (linkBegin.next() && linkSeq != nullptr)
  {
    linkSeq->reset();  // Unreachable (id=1 is the key); unfinished rows break chains.
  }
  return true;
}

bool finishResultsRevisionLink(
  QSqlDatabase& db,
  const qint64 linkSeq,
  const QStringList& groupKeys,
  const bool groupKeyCaptureComplete,
  QString* errorMessage)
{
  // Typed NULL = unknown keys; a non-null '' = no visible group changed.
  QVariant linkKeys{QMetaType::fromType<QString>()};
  if (groupKeyCaptureComplete && groupKeys.size() <= DatabaseManager::kMaxSummaryPatchGroups)
  {
    linkKeys = groupKeys.isEmpty() ? QStringLiteral("") : groupKeys.join(QLatin1Char(' '));
  }
  QString linkError;
  const auto execLink = [&db, &linkError](const QString& sql, const QVariantList& values) {
    QSqlQuery link(db);
    if (!link.prepare(sql))
    {
      linkError = link.lastError().text();
      return -1;
    }
    for (const QVariant& value : values)
    {
      link.addBindValue(value);
    }
    if (!link.exec())
    {
      linkError = link.lastError().text();
      return -1;
    }
    return link.numRowsAffected();
  };
  if (
    execLink(
      QStringLiteral(
        "UPDATE results_revision_log SET end_revision="
        "(SELECT revision FROM results_revision WHERE id=1),group_keys=? WHERE seq=?"),
      {linkKeys, linkSeq})
      != 1
    // A link that changed nothing joins no chain, so it keeps no row.
    || execLink(
         QStringLiteral(
           "DELETE FROM results_revision_log WHERE seq=? AND end_revision=base_revision"),
         {linkSeq})
         < 0
    || execLink(QStringLiteral("DELETE FROM results_revision_log WHERE seq<=?-256"), {linkSeq}) < 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = linkError.isEmpty()
                        ? QStringLiteral("The results revision link was not finished.")
                        : linkError;
    }
    return false;
  }
  return true;
}

}  // namespace dedup::db_internal
