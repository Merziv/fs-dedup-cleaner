#include "DurableScanState.h"
#include "DurableScanStateInternal.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QLoggingCategory>
#include <QtCore/QSet>
#include <QtCore/QVariant>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace dedup {
using namespace durable_scan_internal;

namespace {

// Leasable-directory predicate shared by leaseNextDirectory and
// hasLeasableDirectory so the safety-net probe can never disagree with the
// lease query. `alias` names the scan_discovery_dirs row. Binds exactly one
// positional value: the current time in ms (cloud retry gate).
QString leasableDirectoryPredicate(const QString& alias)
{
  return QStringLiteral(
    "%1.state=0 AND NOT EXISTS(SELECT 1 FROM scan_discovery_cloud_work AS cloud "
    "WHERE cloud.session_id=%1.session_id AND cloud.work_kind=1 "
    "AND cloud.work_id=%1.id AND cloud.next_retry_ms>?) "
    "AND (%1.parent_directory_id IS NULL OR EXISTS("
    "SELECT 1 FROM scan_discovery_dirs AS parent "
    "WHERE parent.id=%1.parent_directory_id AND (parent.state IN(2,3) "
    "OR (parent.cloud_backed=1 AND parent.state IN(0,1)))))").arg(alias);
}

// A restart replaces the durable frontier for the affected physical volume.
// Its old witness/dispositions therefore cannot be replayed, even when the
// caller keeps the session generation.  A session-wide generation rollover is
// different: unaffected volumes retain their fixed fences, but their witness
// identity must be rebound to the new session generation in the same writer
// transaction.  Keeping this mutation here makes restartScope and
// restartSubtree share the same stale-witness boundary.
bool retireJournalMaterializationForRestart(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<QByteArray>& affectedVolumeKeys,
  const bool startsNewPlanGeneration,
  const int newGeneration,
  QString* errorMessage)
{
  QSqlQuery remove(database);
  if (!remove.prepare(QStringLiteral(
        "DELETE FROM scan_discovery_journal_materialization_witness "
        "WHERE session_id=? AND volume_key=?")))
  {
    return fail(remove, errorMessage);
  }
  for (const QByteArray& volumeKey : affectedVolumeKeys)
  {
    if (volumeKey.isEmpty())
    {
      continue;
    }
    remove.bindValue(0, sessionId);
    remove.bindValue(1, volumeKey);
    if (!remove.exec())
    {
      return fail(remove, errorMessage);
    }
    remove.finish();
  }

  // A restarted volume cannot safely retain a directoryless candidate from
  // the old physical traversal.  Keep terminal history, but retire only the
  // bounded active lane for the affected volume and clear its lease so an old
  // worker cannot publish into the replacement generation.  The session and
  // volume predicates keep this from becoming a global candidate sweep.
  QSqlQuery retireCandidates(database);
  if (!retireCandidates.prepare(QStringLiteral(
        "UPDATE scan_discovery_journal_candidates SET state=3,lease_run_id=0,"
        "lease_token=NULL,error=CASE WHEN error='' THEN ? ELSE error END,updated_ms=? "
        "WHERE session_id=? AND volume_key=? AND state IN (0,1)")))
  {
    return fail(retireCandidates, errorMessage);
  }
  for (const QByteArray& volumeKey : affectedVolumeKeys)
  {
    if (volumeKey.isEmpty())
    {
      continue;
    }
    retireCandidates.bindValue(
      0, QStringLiteral("The journal candidate was retired by a scope restart."));
    retireCandidates.bindValue(1, nowMs());
    retireCandidates.bindValue(2, sessionId);
    retireCandidates.bindValue(3, volumeKey);
    if (!retireCandidates.exec())
    {
      return fail(retireCandidates, errorMessage);
    }
    retireCandidates.finish();
  }
  if (!startsNewPlanGeneration)
  {
    return true;
  }

  QSqlQuery rebind(database);
  if (!rebind.prepare(QStringLiteral(
        "UPDATE scan_discovery_journal_materialization_witness "
        "SET generation=?,updated_ms=? WHERE session_id=?")))
  {
    return fail(rebind, errorMessage);
  }
  rebind.bindValue(0, newGeneration);
  rebind.bindValue(1, nowMs());
  rebind.bindValue(2, sessionId);
  if (!rebind.exec())
  {
    return fail(rebind, errorMessage);
  }
  return true;
}

// A leased directory composes compact leaf rows against its scope locator.
// Without that scope metadata the rows fall back to the full-path lane.
bool compactDiscoveryScopeMetadataAvailable(
  const QSqlDatabase& database, const qint64 sessionId, const int scopeOrdinal)
{
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "SELECT 1 FROM scan_discovery_scopes "
    "WHERE session_id=? AND scope_kind=0 AND ordinal=? AND locator<>'' LIMIT 1"));
  query.bindValue(0, sessionId);
  query.bindValue(1, scopeOrdinal);
  return query.exec() && query.next();
}

// Discovery publication must not use large multi-row VALUES statements.
// Qt's SQLite driver advertises named placeholders, so QSqlResult rewrites
// every positional `?` into `:0`, `:1`, ... before sqlite3_prepare, and SQLite
// resolves each named parameter with a linear scan of the names seen so far.
// Parsing a statement with P placeholders is therefore O(P^2): a 256-row,
// 17-column page (4,352 parameters) spent tens of milliseconds in the parser
// and made the single discovery writer the scan bottleneck.  Prepare one
// single-row statement per page and step it once per row instead.  The parse
// cost becomes constant, binding stays linear, and the enclosing enumeration
// transaction still provides atomicity, ordering and rollback on an invalid
// row.  Qt keeps bound values across exec(), so per-page constants are bound
// once.
bool insertDiscoveryFileRows(
  QSqlDatabase& database,
  const qint64 sessionId,
  const qint64 directoryId,
  const bool compactDiscovery,
  const QVector<DiscoveryFileCandidate>& fileCandidates,
  const qsizetype offset,
  const qsizetype count,
  const qint64 timestamp,
  QString* errorMessage)
{
  if (count <= 0)
  {
    return true;
  }

  const QString columns = compactDiscovery
                            ? QStringLiteral(
                                "session_id,directory_id,entry_kind,entry_key,leaf_name,volume_serial,file_id,"
                                "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms,"
                                "file_modified_ms,file_accessed_ms,attributes,reparse_tag,created_ms,updated_ms")
                            : QStringLiteral(
                                "session_id,directory_id,entry_kind,entry_key,relative_path,volume_serial,file_id,"
                                "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms,"
                                "file_modified_ms,file_accessed_ms,attributes,reparse_tag,created_ms,updated_ms");
  QSqlQuery query(database);
  if (!query.prepare(
        QStringLiteral("INSERT OR IGNORE INTO scan_discovery_file_spool(") + columns
        + QStringLiteral(") VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")))
  {
    return fail(query, errorMessage);
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, directoryId);
  query.bindValue(2, compactDiscovery ? 0 : 1);
  query.bindValue(16, timestamp);
  query.bindValue(17, timestamp);
  for (qsizetype index = 0; index < count; ++index)
  {
    const DiscoveryFileCandidate& file = fileCandidates.at(offset + index);
    std::optional<QString> leafName;
    std::optional<QByteArray> leafKey;
    if (compactDiscovery)
    {
      leafName = compactDiscoveryLeafName(QStringView(file.relativePath));
      // compactDiscoveryLeafName already validated the component.
      leafKey = leafName ? std::optional<QByteArray>(
                             encodeCompactDiscoveryLeafKey(QStringView(*leafName)))
                         : std::optional<QByteArray>{};
      if (!leafName || !leafKey)
      {
        return fail(QStringLiteral("A discovered file has an invalid relative leaf name."), errorMessage);
      }
    }
    if (
      file.relativePath.isEmpty() || file.pathKey.isEmpty() || !validIdentity(file.volumeSerial, 8)
      || !validIdentity(file.fileId, 16) || !validIdentity(file.parentVolumeSerial, 8)
      || !validIdentity(file.parentFileId, 16))
    {
      return fail(QStringLiteral("A discovered file identity is invalid."), errorMessage);
    }

    if (compactDiscovery)
    {
      query.bindValue(3, *leafKey);
      query.bindValue(4, *leafName);
    }
    else
    {
      query.bindValue(3, file.pathKey);
      query.bindValue(4, file.relativePath);
    }
    query.bindValue(5, file.volumeSerial);
    query.bindValue(6, file.fileId);
    query.bindValue(7, file.parentVolumeSerial);
    query.bindValue(8, file.parentFileId);
    query.bindValue(9, static_cast<int>(file.mediaType));
    query.bindValue(10, file.sizeBytes);
    query.bindValue(11, file.createdMs);
    query.bindValue(12, file.modifiedMs);
    query.bindValue(13, file.accessedMs);
    query.bindValue(14, file.attributes);
    query.bindValue(15, file.reparseTag);
    if (!query.exec())
    {
      return fail(query, errorMessage);
    }
  }
  return true;
}

// Child directories use the same single-row prepared statement strategy as
// file rows (see insertDiscoveryFileRows).  The enclosing enumeration
// transaction preserves atomicity and ordering, including INSERT OR IGNORE
// de-duplication.
bool insertDiscoveryChildDirectoryRows(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  const QVector<DiscoveryChildDirectory>& childDirectories,
  const qsizetype offset,
  const qsizetype count,
  qint64* insertedCount,
  QString* errorMessage)
{
  if (count <= 0)
  {
    return true;
  }

  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO scan_discovery_dirs("
        "session_id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
        "directory_file_id,parent_directory_id,state,cloud_backed) "
        "VALUES (?,?,?,?,?,?,?,?,0,?)")))
  {
    return fail(query, errorMessage);
  }

  query.bindValue(0, leasedDirectory.sessionId);
  query.bindValue(1, leasedDirectory.scopeOrdinal);
  query.bindValue(2, leasedDirectory.generation);
  query.bindValue(7, leasedDirectory.id);
  for (qsizetype index = 0; index < count; ++index)
  {
    const DiscoveryChildDirectory& child = childDirectories.at(offset + index);
    if (
      child.relativePathKey.isEmpty() || child.volumeKey.isEmpty()
      || !validIdentity(child.directoryFileId, 16))
    {
      return fail(QStringLiteral("A child directory identity is invalid."), errorMessage);
    }
    query.bindValue(3, child.relativePath);
    query.bindValue(4, child.relativePathKey);
    query.bindValue(5, child.volumeKey);
    query.bindValue(6, child.directoryFileId);
    query.bindValue(8, child.cloudBacked || leasedDirectory.cloudBacked);
    if (!query.exec())
    {
      return fail(query, errorMessage);
    }
    if (insertedCount != nullptr && query.numRowsAffected() > 0)
    {
      *insertedCount += query.numRowsAffected();
    }
  }
  return true;
}

DirectoryIssueReasonCategory classifyDirectoryIssueReason(const QString& reason)
{
  const QString normalized = reason.trimmed().toLower();
  if (normalized.contains(QStringLiteral("identity")))
  {
    return DirectoryIssueReasonCategory::IdentityChanged;
  }
  if (
    normalized.contains(QStringLiteral("reopen"))
    || normalized.contains(QStringLiteral("reauthor"))
    || normalized.contains(QStringLiteral("access"))
    || normalized.contains(QStringLiteral("denied"))
    || normalized.contains(QStringLiteral("traversal proof"))
    || normalized.contains(QStringLiteral("walker proof"))
    || normalized.contains(QStringLiteral("open-relative")))
  {
    return DirectoryIssueReasonCategory::SafeReopenFailure;
  }
  return DirectoryIssueReasonCategory::Other;
}

bool upsertDirectoryIssue(
  QSqlDatabase& database,
  const DiscoveryDirectory& directory,
  const DirectoryIssueReasonCategory category,
  const QString& reason,
  QString* errorMessage,
  const DirectoryIssueFailureDetails* details = nullptr)
{
  QSqlQuery identity(database);
  identity.prepare(QStringLiteral(
    "SELECT scopes.path_key, scopes.locator, dirs.relative_path_key, dirs.relative_path "
    "FROM scan_discovery_dirs AS dirs "
    "JOIN scan_discovery_scopes AS scopes "
    "ON scopes.session_id = dirs.session_id AND scopes.scope_kind = 0 "
    "AND scopes.ordinal = dirs.scope_ordinal "
    "WHERE dirs.id = ? AND dirs.session_id = ? AND dirs.scope_ordinal = ?"));
  identity.bindValue(0, directory.id);
  identity.bindValue(1, directory.sessionId);
  identity.bindValue(2, directory.scopeOrdinal);
  if (!identity.exec() || !identity.next())
  {
    return fail(
      identity.lastError().text().isEmpty()
        ? QStringLiteral("The directory issue could not be associated with its scan scope.")
        : identity.lastError().text(),
      errorMessage);
  }

  const QByteArray scopePathKey = identity.value(0).toByteArray();
  const QString scopeLocator = identity.value(1).toString();
  const QByteArray directoryPathKey = identity.value(2).toByteArray();
  const QString directoryLocator =
    joinedDirectoryLocator(scopeLocator, identity.value(3).toString());
  // Intrinsic Windows roots are policy skips rather than traversal failures.
  // Do not create issue rows for a frontier path that reaches this writer
  // through a non-walker discovery route.
  if (dedup::isIntrinsicProtectedRootPath(directoryLocator.toStdWString()))
  {
    return true;
  }
  const QString durableReason = reason.trimmed().left(2048);
  if (
    scopePathKey.isEmpty() || directoryPathKey.isEmpty() || scopeLocator.isEmpty()
    || directoryLocator.isEmpty() || durableReason.isEmpty())
  {
    return fail(QStringLiteral("The directory issue identity is incomplete."), errorMessage);
  }

  const qint64 timestamp = nowMs();
  QSqlQuery issue(database);
  issue.prepare(QStringLiteral(
    "INSERT INTO scan_directory_issues("
    "session_id, scope_ordinal, scope_path_key, directory_path_key, "
    "scope_locator, directory_locator, reason_category, reason_text, "
    "first_seen_ms, last_seen_ms, occurrence_count, failure_code, failure_operation, "
    "native_error_domain, native_error, failure_detail, resolution, resolved_ms) "
    "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 1, ?, ?, ?, ?, IFNULL(?, ''), 0, NULL) "
    "ON CONFLICT(session_id, scope_path_key, directory_path_key, reason_category) "
    "DO UPDATE SET "
    "scope_ordinal = excluded.scope_ordinal, "
    "scope_locator = excluded.scope_locator, "
    "directory_locator = excluded.directory_locator, "
    "reason_text = excluded.reason_text, "
    "last_seen_ms = excluded.last_seen_ms, "
    "occurrence_count = scan_directory_issues.occurrence_count + 1, "
    "failure_code = excluded.failure_code, "
    "failure_operation = excluded.failure_operation, "
    "native_error_domain = excluded.native_error_domain, "
    "native_error = excluded.native_error, "
    "failure_detail = excluded.failure_detail, "
    "resolution = 0, resolved_ms = NULL"));
  issue.bindValue(0, directory.sessionId);
  issue.bindValue(1, directory.scopeOrdinal);
  issue.bindValue(2, scopePathKey);
  issue.bindValue(3, directoryPathKey);
  issue.bindValue(4, scopeLocator);
  issue.bindValue(5, directoryLocator);
  issue.bindValue(6, static_cast<int>(category));
  issue.bindValue(7, durableReason);
  issue.bindValue(8, timestamp);
  issue.bindValue(9, timestamp);
  issue.bindValue(10, details != nullptr ? details->failureCode : -1);
  issue.bindValue(11, details != nullptr ? details->failureOperation : -1);
  issue.bindValue(12, details != nullptr ? details->nativeErrorDomain : 0);
  issue.bindValue(13, details != nullptr ? details->nativeError : 0);
  issue.bindValue(
    14,
    details != nullptr ? QVariant(details->detail.left(2048)) : QVariant(QStringLiteral("")));
  if (!issue.exec())
  {
    return fail(issue, errorMessage);
  }
  return true;
}

bool bindIdsAndExecute(
  QSqlDatabase& database,
  const QString& prefix,
  const qint64 sessionId,
  const QVector<qint64>& ids,
  const QList<QVariant>& trailingValues,
  QString* errorMessage)
{
  if (ids.isEmpty())
  {
    return true;
  }
  const QSet<qint64> uniqueIds(ids.begin(), ids.end());
  if (uniqueIds.size() != ids.size() || std::any_of(ids.cbegin(), ids.cend(), [](const qint64 id) {
        return id <= 0;
      }))
  {
    return fail(
      QStringLiteral("A durable batch contains duplicate or invalid identifiers."), errorMessage);
  }
  QStringList placeholders;
  placeholders.reserve(ids.size());
  for (qsizetype index = 0; index < ids.size(); ++index)
  {
    placeholders.push_back(QStringLiteral("?"));
  }
  QSqlQuery query(database);
  if (!query.prepare(prefix.arg(placeholders.join(QLatin1Char(',')))))
  {
    return fail(query, errorMessage);
  }
  int bindIndex = 0;
  for (const QVariant& value : trailingValues)
  {
    query.bindValue(bindIndex++, value);
  }
  query.bindValue(bindIndex++, sessionId);
  for (const qint64 id : ids)
  {
    query.bindValue(bindIndex++, id);
  }
  if (!query.exec())
  {
    return fail(query, errorMessage);
  }
  if (query.numRowsAffected() != ids.size())
  {
    return fail(
      QStringLiteral("A durable batch item was stale or outside its session."), errorMessage);
  }
  return true;
}

bool sessionIsResumable(
  QSqlDatabase& database, const qint64 sessionId, bool* resumable, QString* errorMessage)
{
  if (resumable != nullptr)
  {
    *resumable = false;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM scan_discovery_sessions "
        "WHERE id=? AND state BETWEEN 0 AND 4)")))
  {
    return fail(query, errorMessage);
  }
  query.bindValue(0, sessionId);
  if (!query.exec() || !query.next())
  {
    return fail(query, errorMessage);
  }
  if (resumable != nullptr)
  {
    *resumable = query.value(0).toBool();
  }
  return true;
}

bool enqueueCompletedDirectoryParent(
  QSqlDatabase& database,
  const qint64 sessionId,
  const qint64 directoryId,
  QString* errorMessage)
{
  QSqlQuery enqueue(database);
  enqueue.prepare(QStringLiteral(
    "INSERT OR IGNORE INTO scan_directory_completion_queue("
    "session_id,directory_id,queued_ms) "
    "SELECT parent.session_id,parent.id,? "
    "FROM scan_discovery_dirs AS completed "
    "JOIN scan_discovery_dirs AS parent ON parent.id=completed.parent_directory_id "
    "WHERE completed.id=? AND completed.session_id=? "
    "AND parent.session_id=? AND parent.state=2 AND parent.pending_file_jobs=0"));
  enqueue.bindValue(0, nowMs());
  enqueue.bindValue(1, directoryId);
  enqueue.bindValue(2, sessionId);
  enqueue.bindValue(3, sessionId);
  return enqueue.exec() ? true : fail(enqueue, errorMessage);
}

bool registerDiscoveryCandidatesInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<DiscoveryFileCandidate>& candidates,
  qint64* insertedCount,
  qint64* discoveredCandidateCount,
  QString* errorMessage)
{
  if (insertedCount != nullptr)
  {
    *insertedCount = 0;
  }
  if (discoveredCandidateCount != nullptr)
  {
    *discoveredCandidateCount = -1;
  }
  if (sessionId <= 0)
  {
    return fail(QStringLiteral("The discovery candidate session is invalid."), errorMessage);
  }
  QSqlQuery planState(database);
  if (!planState.prepare(QStringLiteral(
        "SELECT candidate_plan_state,generation,discovered_candidates "
        "FROM scan_discovery_sessions WHERE id=? AND state<>6")))
  {
    return fail(planState, errorMessage);
  }
  planState.bindValue(0, sessionId);
  if (!planState.exec() || !planState.next())
  {
    return fail(
      planState.lastError().text().isEmpty()
        ? QStringLiteral("The discovery candidate session is unavailable.")
        : planState.lastError().text(),
      errorMessage);
  }
  const bool planWasClosed =
    planState.value(0).toInt() == static_cast<int>(DiscoveryCandidatePlanState::Closed);
  const int planGeneration = planState.value(1).toInt();
  const qint64 discoveredBefore = qMax<qint64>(0, planState.value(2).toLongLong());
  if (planGeneration <= 0)
  {
    return fail(QStringLiteral("The discovery candidate generation is invalid."), errorMessage);
  }
  planState.finish();

  // The membership table is the durable exact-total ledger and can retain
  // millions of rows from older sessions.  Inserting unordered keys made
  // directory publication proportional to random B-tree I/O: a 4,096-file
  // envelope could hold the sole writer for minutes on a cold cache.  Sort the
  // bounded envelope before publishing it.
  QVector<QByteArray> orderedKeys;
  orderedKeys.reserve(candidates.size());
  for (const DiscoveryFileCandidate& candidate : candidates)
  {
    if (candidate.pathKey.isEmpty())
    {
      return fail(QStringLiteral("A discovery candidate has an empty path key."), errorMessage);
    }
    orderedKeys.push_back(candidate.pathKey);
  }
  std::ranges::sort(orderedKeys);
  orderedKeys.erase(std::unique(orderedKeys.begin(), orderedKeys.end()), orderedKeys.end());

  qint64 inserted = 0;
  if (!upsertDiscoveryCandidateMembershipKeys(
        database, sessionId, planGeneration, orderedKeys, &inserted, errorMessage))
  {
    return false;
  }

  if (planWasClosed && inserted > 0)
  {
    // A closed plan is a fenced snapshot.  The surrounding enumeration
    // transaction will roll back these inserts, leaving the candidate for a
    // fresh discovery generation instead of silently reopening the exact
    // total after a stale completion callback.
    return fail(
      QStringLiteral("The closed discovery candidate plan cannot admit new paths."), errorMessage);
  }

  // Replaying an already durable path is a no-op. In particular, do not touch
  // the plan state when a duplicate arrives after the discovery fence closed;
  // otherwise a harmless retry would reopen an exact plan forever.
  if (inserted == 0)
  {
    if (insertedCount != nullptr)
    {
      *insertedCount = 0;
    }
    if (discoveredCandidateCount != nullptr)
    {
      *discoveredCandidateCount = discoveredBefore;
    }
    return true;
  }

  QSqlQuery reopen(database);
  if (!reopen.prepare(QStringLiteral(
        "UPDATE scan_discovery_sessions SET "
        "discovered_candidates = CASE "
        "WHEN discovered_candidates > 9223372036854775807 - ? "
        "THEN 9223372036854775807 "
        "ELSE discovered_candidates + ? END, "
        "candidate_plan_state = 0, updated_ms = ? WHERE id = ? AND state <> 6")))
  {
    return fail(reopen, errorMessage);
  }
  reopen.bindValue(0, inserted);
  reopen.bindValue(1, inserted);
  reopen.bindValue(2, nowMs());
  reopen.bindValue(3, sessionId);
  if (!reopen.exec() || reopen.numRowsAffected() != 1)
  {
    return fail(
      reopen.lastError().text().isEmpty()
        ? QStringLiteral("The discovery session disappeared while registering candidates.")
        : reopen.lastError().text(),
      errorMessage);
  }
  if (insertedCount != nullptr)
  {
    *insertedCount = inserted;
  }
  if (discoveredCandidateCount != nullptr)
  {
    *discoveredCandidateCount =
      inserted > std::numeric_limits<qint64>::max() - discoveredBefore
        ? std::numeric_limits<qint64>::max()
        : discoveredBefore + inserted;
  }
  return true;
}

bool ensureSpoolVolumeCounterSchema(
  QSqlDatabase& database, qint64 sessionId, QString* errorMessage);

bool promoteDeferredFileCandidates(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (!ensureSpoolVolumeCounterSchema(database, sessionId, errorMessage))
  {
    database.rollback();
    return false;
  }

  // INSERT OR IGNORE can legitimately skip a spool row that already exists
  // in the active queue after restart recovery.  Identify those rows before
  // insertion so their directory job counters can be reconciled atomically.
  const auto checkedCandidateCountAdd = [](const qint64 left, const qint64 right) {
    if (left < 0 || right < 0)
    {
      return std::optional<qint64>{};
    }
    if (right > std::numeric_limits<qint64>::max() - left)
    {
      return std::optional<qint64>{};
    }
    return std::optional<qint64>{left + right};
  };

  struct VolumeCapacity final
  {
    QByteArray key;
    qint64 pending = 0;
    bool hasSpool = false;
  };
  QVector<VolumeCapacity> volumes;
  QSqlQuery volumeState(database);
  volumeState.prepare(QStringLiteral(
    "SELECT volume.volume_key,"
    "MAX(0,COALESCE(counts.pending_count,0)-("
    "SELECT COUNT(*) FROM scan_discovery_cloud_work AS cloud "
    "JOIN scan_discovery_files AS parked ON parked.id=cloud.work_id "
    "AND parked.session_id=cloud.session_id AND parked.state=0 "
    "JOIN scan_discovery_dirs AS owner ON owner.id=parked.directory_id "
    "WHERE cloud.session_id=volume.session_id AND cloud.work_kind=0 "
    "AND owner.volume_key=volume.volume_key)),"
    "COALESCE(counts.leased_count,0),"
    "COALESCE(spool_counts.spooled_count,0)>0 "
    "FROM scan_discovery_volumes AS volume "
    "LEFT JOIN scan_discovery_active_volume_counts AS counts "
    "ON counts.session_id=volume.session_id AND counts.volume_key=volume.volume_key "
    "LEFT JOIN scan_discovery_spool_volume_counts AS spool_counts "
    "ON spool_counts.session_id=volume.session_id AND spool_counts.volume_key=volume.volume_key "
    "WHERE volume.session_id=? AND NOT EXISTS("
    "SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
    "WHERE deferred.session_id=volume.session_id AND deferred.volume_key=volume.volume_key "
    "AND deferred.is_deferred=1) ORDER BY volume.volume_key"));
  volumeState.bindValue(0, sessionId);
  if (!volumeState.exec())
  {
    return rollback(database, volumeState, errorMessage);
  }
  qint64 totalPending = 0;
  while (volumeState.next())
  {
    bool pendingOk = false;
    bool leasedOk = false;
    const qint64 pending = volumeState.value(1).toLongLong(&pendingOk);
    const qint64 leased = volumeState.value(2).toLongLong(&leasedOk);
    const std::optional<qint64> volumePending =
      pendingOk && leasedOk ? checkedCandidateCountAdd(pending, leased) : std::nullopt;
    if (
      !volumePending.has_value() || *volumePending > kMaximumPendingDiscoveryFiles)
    {
      return rollback(
        database,
        QStringLiteral("The active discovery candidate counters are invalid."),
        errorMessage);
    }
    const std::optional<qint64> nextTotal =
      checkedCandidateCountAdd(totalPending, *volumePending);
    if (!nextTotal.has_value() || *nextTotal > kMaximumPendingDiscoveryFiles)
    {
      return rollback(
        database,
        QStringLiteral("The active discovery candidate total exceeds its durable limit."),
        errorMessage);
    }
    VolumeCapacity volume{
      .key = volumeState.value(0).toByteArray(),
      .pending = *volumePending,
      .hasSpool = volumeState.value(3).toBool(),
    };
    totalPending = *nextTotal;
    volumes.push_back(std::move(volume));
  }
  QSqlQuery createPromotionKeys(database);
  if (!createPromotionKeys.exec(QStringLiteral(
        "CREATE TEMP TABLE IF NOT EXISTS dedup_deferred_file_promotion_keys("
        "session_id INTEGER NOT NULL,"
        "directory_id INTEGER NOT NULL,"
        "entry_kind INTEGER NOT NULL,"
        "entry_key BLOB NOT NULL,"
        "PRIMARY KEY(session_id,directory_id,entry_kind,entry_key)) WITHOUT ROWID")))
  {
    return rollback(database, createPromotionKeys, errorMessage);
  }
  QSqlQuery createDuplicateCounts(database);
  if (!createDuplicateCounts.exec(QStringLiteral(
        "CREATE TEMP TABLE IF NOT EXISTS dedup_deferred_file_duplicate_counts("
        "directory_id INTEGER PRIMARY KEY,duplicate_count INTEGER NOT NULL "
        "CHECK(duplicate_count>0)) WITHOUT ROWID")))
  {
    return rollback(database, createDuplicateCounts, errorMessage);
  }
  qint64 available = kMaximumPendingDiscoveryFiles - totalPending;
  qint64 promotionBudget = std::min(available, kDiscoverySpoolPromotionBatchSize);
  struct PromotionOutcome final
  {
    qint64 selected = 0;
    qint64 inserted = 0;
    bool valid = true;
  };
  const auto promoteForVolume = [&](const QByteArray& volumeKey, const qint64 maximumRows) {
    if (maximumRows <= 0)
    {
      return PromotionOutcome{};
    }
    QSqlQuery clearPromotionKeys(database);
    if (!clearPromotionKeys.exec(
          QStringLiteral("DELETE FROM temp.dedup_deferred_file_promotion_keys")))
    {
      rollback(database, clearPromotionKeys, errorMessage);
      return PromotionOutcome{.valid = false};
    }
    QSqlQuery clearDuplicateCounts(database);
    if (!clearDuplicateCounts.exec(
          QStringLiteral("DELETE FROM temp.dedup_deferred_file_duplicate_counts")))
    {
      rollback(database, clearDuplicateCounts, errorMessage);
      return PromotionOutcome{.valid = false};
    }

    // First materialize only this volume's bounded spool prefix.  The
    // directory index narrows the join before it ever touches the session's
    // unrelated spool rows; the subsequent writes/deletes are primary-key
    // probes into this small temporary set.
    QSqlQuery selectPromotionKeys(database);
    selectPromotionKeys.prepare(QStringLiteral(
      "INSERT INTO temp.dedup_deferred_file_promotion_keys("
      "session_id,directory_id,entry_kind,entry_key) "
      "SELECT spool.session_id,spool.directory_id,spool.entry_kind,spool.entry_key "
      "FROM scan_discovery_dirs AS directory "
      "INDEXED BY idx_scan_discovery_dirs_volume_spool_promotable "
      "CROSS JOIN scan_discovery_file_spool AS spool "
      "WHERE directory.session_id=? AND directory.volume_key=? "
      "AND (directory.state=1 OR (directory.state IN (0,2) "
      "AND directory.pending_file_jobs>0)) "
      "AND spool.session_id=directory.session_id AND spool.directory_id=directory.id "
      // The outer index is ordered by state/directory id and the spool
      // clustered primary key by (directory_id, entry_kind, entry_key).
      // This preserves deterministic per-lane ordering without a volume-wide
      // temporary sort.
      "ORDER BY directory.state,directory.id,spool.entry_kind,spool.entry_key LIMIT ?"));
    selectPromotionKeys.bindValue(0, sessionId);
    selectPromotionKeys.bindValue(1, volumeKey);
    selectPromotionKeys.bindValue(2, maximumRows);
    if (!selectPromotionKeys.exec())
    {
      rollback(database, selectPromotionKeys, errorMessage);
      return PromotionOutcome{.valid = false};
    }
    qint64 selected = qMax<qint64>(0, selectPromotionKeys.numRowsAffected());
    if (selected < maximumRows)
    {
      // A cloud directory can stall immediately after committing its first
      // spool batch, before promotion gives it a pending-file counter. Keep
      // that prefix runnable while its parent is parked. The sparse cloud
      // records avoid widening the normal indexed directory admission lane.
      QSqlQuery selectParkedCloudPrefix(database);
      selectParkedCloudPrefix.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO temp.dedup_deferred_file_promotion_keys("
        "session_id,directory_id,entry_kind,entry_key) "
        "SELECT spool.session_id,spool.directory_id,spool.entry_kind,spool.entry_key "
        "FROM scan_discovery_cloud_work AS cloud "
        "CROSS JOIN scan_discovery_dirs AS directory "
        "CROSS JOIN scan_discovery_file_spool AS spool "
        "WHERE cloud.session_id=? AND cloud.work_kind=1 "
        "AND directory.id=cloud.directory_id AND directory.session_id=cloud.session_id "
        "AND directory.volume_key=? AND directory.state=0 AND directory.cloud_backed=1 "
        "AND directory.pending_file_jobs=0 "
        "AND spool.session_id=directory.session_id AND spool.directory_id=directory.id "
        "ORDER BY cloud.work_id,spool.entry_kind,spool.entry_key LIMIT ?"));
      selectParkedCloudPrefix.bindValue(0, sessionId);
      selectParkedCloudPrefix.bindValue(1, volumeKey);
      selectParkedCloudPrefix.bindValue(2, maximumRows - selected);
      if (!selectParkedCloudPrefix.exec())
      {
        rollback(database, selectParkedCloudPrefix, errorMessage);
        return PromotionOutcome{.valid = false};
      }
      selected += qMax<qint64>(0, selectParkedCloudPrefix.numRowsAffected());
    }
    if (selected == 0)
    {
      return PromotionOutcome{};
    }

    // Spell out the non-empty predicates from both partial identity indexes:
    // SQLite cannot infer them from equality, and otherwise this correlated
    // probe scans the historical candidate table once per selected spool row.
    QSqlQuery collectDuplicateCounts(database);
    collectDuplicateCounts.prepare(QStringLiteral(
      "INSERT INTO temp.dedup_deferred_file_duplicate_counts("
      "directory_id,duplicate_count) "
      "SELECT selected.directory_id,COUNT(*) "
      "FROM temp.dedup_deferred_file_promotion_keys AS selected "
      "WHERE EXISTS("
      "SELECT 1 FROM scan_discovery_files AS active "
      "WHERE active.session_id=selected.session_id AND ("
      "(selected.entry_kind=0 AND active.leaf_key IS NOT NULL AND length(active.leaf_key)>0 "
      "AND active.directory_id=selected.directory_id AND active.leaf_key=selected.entry_key) OR "
      "(selected.entry_kind=1 AND active.leaf_key IS NULL "
      "AND active.path_key IS NOT NULL AND length(active.path_key)>0 "
      "AND active.path_key=selected.entry_key))) "
      "GROUP BY selected.directory_id"));
    if (!collectDuplicateCounts.exec())
    {
      rollback(database, collectDuplicateCounts, errorMessage);
      return PromotionOutcome{.valid = false};
    }

    QSqlQuery promote(database);
    promote.prepare(QStringLiteral(
      "INSERT OR IGNORE INTO scan_discovery_files("
      "session_id,directory_id,relative_path,path_key,leaf_name,leaf_key,volume_serial,file_id,"
      "parent_volume_serial,parent_file_id,media_type,size_bytes,file_created_ms,"
      "file_modified_ms,file_accessed_ms,attributes,reparse_tag,state,created_ms,updated_ms) "
      "SELECT spool.session_id,spool.directory_id,spool.relative_path,"
      "CASE WHEN spool.entry_kind=1 THEN spool.entry_key ELSE NULL END,"
      "spool.leaf_name,"
      "CASE WHEN spool.entry_kind=0 THEN spool.entry_key ELSE NULL END,"
      "spool.volume_serial,spool.file_id,"
      "spool.parent_volume_serial,spool.parent_file_id,spool.media_type,spool.size_bytes,"
      "spool.file_created_ms,spool.file_modified_ms,spool.file_accessed_ms,spool.attributes,"
      "spool.reparse_tag,0,spool.created_ms,spool.updated_ms "
      "FROM temp.dedup_deferred_file_promotion_keys AS selected "
      "CROSS JOIN scan_discovery_file_spool AS spool "
      "WHERE spool.session_id=selected.session_id AND spool.directory_id=selected.directory_id "
      "AND spool.entry_kind=selected.entry_kind AND spool.entry_key=selected.entry_key"));
    if (!promote.exec())
    {
      rollback(database, promote, errorMessage);
      return PromotionOutcome{.valid = false};
    }
    const qint64 inserted = qMax<qint64>(0, promote.numRowsAffected());
    // A directory whose native walker is still leased starts with no
    // authoritative pending_file_jobs count: finishDirectoryEnumeration will
    // compute it once the walk ends.  Its already-promoted prefix must still
    // be leaseable by the validation feeder, so account for the selected
    // spool rows while that directory remains partially enumerated (leased,
    // or parked after a cloud stall). Duplicate spool
    // rows are subtracted by decrementCounters below, leaving only genuinely
    // new active rows in the interim count. Enumerated directories already
    // include their spool rows in pending_file_jobs and must not be bumped.
    QSqlQuery accountLeasedDirectoryRows(database);
    accountLeasedDirectoryRows.prepare(QStringLiteral(
      "UPDATE scan_discovery_dirs SET pending_file_jobs=pending_file_jobs+("
      "SELECT COUNT(*) FROM temp.dedup_deferred_file_promotion_keys AS selected "
      "WHERE selected.session_id=scan_discovery_dirs.session_id "
      "AND selected.directory_id=scan_discovery_dirs.id) "
      "WHERE session_id=? AND (state=1 OR (state=0 AND cloud_backed=1)) "
      "AND id IN(SELECT DISTINCT directory_id FROM temp.dedup_deferred_file_promotion_keys)"));
    accountLeasedDirectoryRows.bindValue(0, sessionId);
    if (!accountLeasedDirectoryRows.exec())
    {
      rollback(database, accountLeasedDirectoryRows, errorMessage);
      return PromotionOutcome{.valid = false};
    }
    QSqlQuery duplicateTotal(database);
    if (!duplicateTotal.exec(QStringLiteral(
          "SELECT COALESCE(SUM(duplicate_count),0) "
          "FROM temp.dedup_deferred_file_duplicate_counts"))
        || !duplicateTotal.next())
    {
      rollback(database, duplicateTotal, errorMessage);
      return PromotionOutcome{.valid = false};
    }
    bool duplicateCountOk = false;
    const qint64 duplicateCount = duplicateTotal.value(0).toLongLong(&duplicateCountOk);
    const std::optional<qint64> accounted =
      duplicateCountOk ? checkedCandidateCountAdd(inserted, duplicateCount) : std::nullopt;
    if (!accounted.has_value() || *accounted != selected)
    {
      rollback(
        database,
        QStringLiteral(
          "A deferred discovery row could not be inserted or matched to an active duplicate."),
        errorMessage);
      return PromotionOutcome{.valid = false};
    }
    // Every selected row was either inserted or proven to be an existing
    // active duplicate by INSERT OR IGNORE.  Retire exactly this bounded set;
    // do not rescan the entire volume (or session) to rediscover identities.
    QSqlQuery removePromoted(database);
    removePromoted.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_file_spool "
      "WHERE (session_id,directory_id,entry_kind,entry_key) IN ("
      "SELECT session_id,directory_id,entry_kind,entry_key "
      "FROM temp.dedup_deferred_file_promotion_keys)"));
    if (!removePromoted.exec())
    {
      rollback(database, removePromoted, errorMessage);
      return PromotionOutcome{.valid = false};
    }

    if (duplicateCount > 0)
    {
      QSqlQuery validateCounters(database);
      validateCounters.prepare(QStringLiteral(
        "SELECT directory.id FROM temp.dedup_deferred_file_duplicate_counts AS duplicate "
        "CROSS JOIN scan_discovery_dirs AS directory "
        "WHERE directory.id=duplicate.directory_id "
        "AND (directory.session_id<>? OR directory.pending_file_jobs<duplicate.duplicate_count) "
        "LIMIT 1"));
      validateCounters.bindValue(0, sessionId);
      if (!validateCounters.exec())
      {
        rollback(database, validateCounters, errorMessage);
        return PromotionOutcome{.valid = false};
      }
      if (validateCounters.next())
      {
        rollback(
          database,
          QStringLiteral("A deferred discovery duplicate has an inconsistent directory counter."),
          errorMessage);
        return PromotionOutcome{.valid = false};
      }

      QSqlQuery decrementCounters(database);
      decrementCounters.prepare(QStringLiteral(
        "UPDATE scan_discovery_dirs SET pending_file_jobs=pending_file_jobs-("
        "SELECT duplicate.duplicate_count "
        "FROM temp.dedup_deferred_file_duplicate_counts AS duplicate "
        "WHERE duplicate.directory_id=scan_discovery_dirs.id) "
        "WHERE id IN(SELECT directory_id "
        "FROM temp.dedup_deferred_file_duplicate_counts) AND session_id=?"));
      decrementCounters.bindValue(0, sessionId);
      if (!decrementCounters.exec())
      {
        rollback(database, decrementCounters, errorMessage);
        return PromotionOutcome{.valid = false};
      }

      QSqlQuery enqueueCompleted(database);
      enqueueCompleted.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO scan_directory_completion_queue("
        "session_id,directory_id,queued_ms) "
        "SELECT directory.session_id,directory.id,? "
        "FROM temp.dedup_deferred_file_duplicate_counts AS duplicate "
        "CROSS JOIN scan_discovery_dirs AS directory "
        "WHERE directory.id=duplicate.directory_id AND directory.session_id=? "
        "AND directory.state=2 AND directory.pending_file_jobs=0"));
      enqueueCompleted.bindValue(0, nowMs());
      enqueueCompleted.bindValue(1, sessionId);
      if (!enqueueCompleted.exec())
      {
        rollback(database, enqueueCompleted, errorMessage);
        return PromotionOutcome{.valid = false};
      }
    }
    return PromotionOutcome{.selected = selected, .inserted = inserted};
  };

  QVector<qsizetype> eligible;
  for (qsizetype index = 0; index < volumes.size(); ++index)
  {
    if (volumes.at(index).hasSpool && volumes.at(index).pending < kDiscoveryVolumeSoftLaneFiles)
    {
      eligible.push_back(index);
    }
  }
  while (available > 0 && promotionBudget > 0 && !eligible.isEmpty())
  {
    const qint64 share = std::max<qint64>(
      1, (promotionBudget + eligible.size() - 1) / eligible.size());
    QVector<qsizetype> remaining;
    for (const qsizetype index : std::as_const(eligible))
    {
      auto& volume = volumes[index];
      const qint64 requested = std::min(
        {share, available, promotionBudget, kDiscoveryVolumeSoftLaneFiles - volume.pending});
      const PromotionOutcome outcome = promoteForVolume(volume.key, requested);
      if (!outcome.valid)
      {
        return false;
      }
      const std::optional<qint64> nextPending =
        checkedCandidateCountAdd(volume.pending, outcome.inserted);
      if (
        !nextPending.has_value() || *nextPending > kMaximumPendingDiscoveryFiles
        || outcome.inserted > available || outcome.selected > promotionBudget)
      {
        return rollback(
          database,
          QStringLiteral("Deferred discovery promotion exceeded its bounded capacity."),
          errorMessage);
      }
      volume.pending = *nextPending;
      available -= outcome.inserted;
      promotionBudget -= outcome.selected;
      volume.hasSpool = outcome.selected == requested;
      if (volume.hasSpool && volume.pending < kDiscoveryVolumeSoftLaneFiles)
      {
        remaining.push_back(index);
      }
    }
    eligible = std::move(remaining);
  }

  eligible.clear();
  for (qsizetype index = 0; index < volumes.size(); ++index)
  {
    if (volumes.at(index).hasSpool)
    {
      eligible.push_back(index);
    }
  }
  while (available > 0 && promotionBudget > 0 && !eligible.isEmpty())
  {
    const qint64 share = std::max<qint64>(
      1, (promotionBudget + eligible.size() - 1) / eligible.size());
    QVector<qsizetype> remaining;
    for (const qsizetype index : std::as_const(eligible))
    {
      auto& volume = volumes[index];
      const qint64 requested = std::min({share, available, promotionBudget});
      const PromotionOutcome outcome = promoteForVolume(volume.key, requested);
      if (!outcome.valid)
      {
        return false;
      }
      const std::optional<qint64> nextPending =
        checkedCandidateCountAdd(volume.pending, outcome.inserted);
      if (
        !nextPending.has_value() || *nextPending > kMaximumPendingDiscoveryFiles
        || outcome.inserted > available || outcome.selected > promotionBudget)
      {
        return rollback(
          database,
          QStringLiteral("Deferred discovery promotion exceeded its bounded capacity."),
          errorMessage);
      }
      volume.pending = *nextPending;
      available -= outcome.inserted;
      promotionBudget -= outcome.selected;
      if (outcome.selected == requested)
      {
        remaining.push_back(index);
      }
    }
    eligible = std::move(remaining);
  }
  return true;
}

// The active candidate queue is bounded, but the durable discovery frontier
// can contain millions of rows.  Counting every pending/leased row before
// each lease therefore turns a cheap admission decision into a full index
// walk.  Keep a tiny per-volume counter table instead.  The triggers make the
// counters follow all existing SQL state transitions (including recovery and
// cascaded deletes), while the initialized bit lets each session seed its
// counters once from the rows it already has.  The counter objects are owned
// by the durable-state layer and created lazily on first use.
constexpr int kActiveCandidateCounterTriggerRevision = 2;

bool ensureActiveCandidateCounterSchema(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  // A session is trusted only once its marker records the current trigger
  // revision (which includes the directory DELETE trigger).  Any other marker
  // is reseeded from the session's rows before the fast counters are used.
  if (sessionId <= 0)
  {
    return fail(QStringLiteral("The active candidate session is invalid."), errorMessage);
  }

  // Every lease asks for these counters.  Once a session has completed its
  // one-time seed, a primary-key marker lookup is enough; avoid replaying the
  // CREATE TABLE/TRIGGER statements (and their schema-cookie invalidation) on
  // every hot-path lease.  Before the first session creates the marker table,
  // the probe simply falls through to the lazy setup below.
  QSqlQuery initializedProbe(database);
  initializedProbe.prepare(QStringLiteral(
    "SELECT initialized,trigger_revision FROM "
    "scan_discovery_active_volume_count_state WHERE session_id=?"));
  initializedProbe.bindValue(0, sessionId);
  if (initializedProbe.exec() && initializedProbe.next())
  {
    if (
      initializedProbe.value(0).toInt() != 0
      && initializedProbe.value(1).toInt() >= kActiveCandidateCounterTriggerRevision)
    {
      return true;
    }
    initializedProbe.finish();
  }

  const auto exec = [&](const QString& sql) {
    QSqlQuery query(database);
    if (!query.exec(sql))
    {
      return fail(query, errorMessage);
    }
    return true;
  };

  if (!exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_active_volume_counts ("
        "session_id INTEGER NOT NULL,"
        "volume_key BLOB NOT NULL,"
        "pending_count INTEGER NOT NULL DEFAULT 0 CHECK(pending_count >= 0),"
        "leased_count INTEGER NOT NULL DEFAULT 0 CHECK(leased_count >= 0),"
        "PRIMARY KEY(session_id,volume_key),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE"
        ") WITHOUT ROWID"))
      || !exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_active_volume_count_state ("
        "session_id INTEGER PRIMARY KEY,"
        "initialized INTEGER NOT NULL DEFAULT 0 CHECK(initialized IN (0,1)),"
        "trigger_revision INTEGER NOT NULL DEFAULT 0,"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE"
        ") WITHOUT ROWID"))
      || !exec(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_discovery_active_count_insert "
        "AFTER INSERT ON scan_discovery_files "
        "WHEN NEW.state IN (0,1) "
        "BEGIN "
        "INSERT INTO scan_discovery_active_volume_counts("
        "session_id,volume_key,pending_count,leased_count) "
        "SELECT NEW.session_id,d.volume_key,CASE WHEN NEW.state=0 THEN 1 ELSE 0 END,"
        "CASE WHEN NEW.state=1 THEN 1 ELSE 0 END "
        "FROM scan_discovery_dirs AS d "
        "WHERE d.id=NEW.directory_id AND d.session_id=NEW.session_id "
        "ON CONFLICT(session_id,volume_key) DO UPDATE SET "
        "pending_count=pending_count+excluded.pending_count,"
        "leased_count=leased_count+excluded.leased_count; "
        "END"))
      || !exec(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_discovery_active_count_update "
        "AFTER UPDATE OF state,directory_id,session_id ON scan_discovery_files "
        "WHEN OLD.state<>NEW.state OR OLD.directory_id<>NEW.directory_id "
        "OR OLD.session_id<>NEW.session_id "
        "BEGIN "
        "UPDATE scan_discovery_active_volume_counts SET "
        "pending_count=MAX(0,pending_count-CASE WHEN OLD.state=0 THEN 1 ELSE 0 END),"
        "leased_count=MAX(0,leased_count-CASE WHEN OLD.state=1 THEN 1 ELSE 0 END) "
        "WHERE session_id=OLD.session_id AND volume_key=("
        "SELECT d.volume_key FROM scan_discovery_dirs AS d "
        "WHERE d.id=OLD.directory_id AND d.session_id=OLD.session_id); "
        "INSERT INTO scan_discovery_active_volume_counts("
        "session_id,volume_key,pending_count,leased_count) "
        "SELECT NEW.session_id,d.volume_key,CASE WHEN NEW.state=0 THEN 1 ELSE 0 END,"
        "CASE WHEN NEW.state=1 THEN 1 ELSE 0 END "
        "FROM scan_discovery_dirs AS d "
        "WHERE NEW.state IN (0,1) AND d.id=NEW.directory_id AND d.session_id=NEW.session_id "
        "ON CONFLICT(session_id,volume_key) DO UPDATE SET "
        "pending_count=pending_count+excluded.pending_count,"
        "leased_count=leased_count+excluded.leased_count; "
        "END"))
      || !exec(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_discovery_active_count_delete "
        "AFTER DELETE ON scan_discovery_files "
        "WHEN OLD.state IN (0,1) "
        "BEGIN "
        "UPDATE scan_discovery_active_volume_counts SET "
        "pending_count=MAX(0,pending_count-CASE WHEN OLD.state=0 THEN 1 ELSE 0 END),"
        "leased_count=MAX(0,leased_count-CASE WHEN OLD.state=1 THEN 1 ELSE 0 END) "
        "WHERE session_id=OLD.session_id AND volume_key=("
        "SELECT d.volume_key FROM scan_discovery_dirs AS d "
        "WHERE d.id=OLD.directory_id AND d.session_id=OLD.session_id); "
        "END")))
  {
    return false;
  }

  // Directory removal can cascade-delete child files after the directory row
  // is gone.  The existing file DELETE trigger then cannot resolve its volume
  // key.  Subtract direct children while OLD still exists; cascaded child
  // directories invoke this trigger independently, so different directories
  // sharing one volume are accounted for without double subtraction.
  if (!exec(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS "
        "trg_scan_discovery_active_count_directory_delete_v2 "
        "BEFORE DELETE ON scan_discovery_dirs "
        "WHEN EXISTS(SELECT 1 FROM scan_discovery_active_volume_counts AS counts "
        "WHERE counts.session_id=OLD.session_id AND counts.volume_key=OLD.volume_key) "
        "BEGIN "
        "UPDATE scan_discovery_active_volume_counts SET "
        "pending_count=MAX(0,pending_count-COALESCE((SELECT COUNT(*) "
        "FROM scan_discovery_files AS file WHERE file.session_id=OLD.session_id "
        "AND file.directory_id=OLD.id AND file.state=0),0)),"
        "leased_count=MAX(0,leased_count-COALESCE((SELECT COUNT(*) "
        "FROM scan_discovery_files AS file WHERE file.session_id=OLD.session_id "
        "AND file.directory_id=OLD.id AND file.state=1),0)) "
        "WHERE session_id=OLD.session_id AND volume_key=OLD.volume_key; "
        "END")))
  {
    return false;
  }

  QSqlQuery state(database);
  state.prepare(QStringLiteral(
    "INSERT OR IGNORE INTO scan_discovery_active_volume_count_state(session_id,initialized) "
    "VALUES(?,0)"));
  state.bindValue(0, sessionId);
  if (!state.exec())
  {
    return fail(state, errorMessage);
  }
  state.finish();

  QSqlQuery initialized(database);
  initialized.prepare(QStringLiteral(
    "SELECT initialized,trigger_revision FROM "
    "scan_discovery_active_volume_count_state WHERE session_id=?"));
  initialized.bindValue(0, sessionId);
  if (!initialized.exec() || !initialized.next())
  {
    return fail(
      initialized.lastError().text().isEmpty()
        ? QStringLiteral("The active candidate counter state is unavailable.")
        : initialized.lastError().text(),
      errorMessage);
  }
  const bool alreadyInitialized = initialized.value(0).toBool();
  const int triggerRevision = initialized.value(1).toInt();
  initialized.finish();
  if (alreadyInitialized && triggerRevision >= kActiveCandidateCounterTriggerRevision)
  {
    return true;
  }

  QSqlQuery reset(database);
  reset.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_active_volume_counts WHERE session_id=?"));
  reset.bindValue(0, sessionId);
  if (!reset.exec())
  {
    return fail(reset, errorMessage);
  }
  reset.finish();

  QSqlQuery seed(database);
  seed.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_active_volume_counts("
    "session_id,volume_key,pending_count,leased_count) "
    "SELECT file.session_id,directory.volume_key,"
    "SUM(CASE WHEN file.state=0 THEN 1 ELSE 0 END),"
    "SUM(CASE WHEN file.state=1 THEN 1 ELSE 0 END) "
    "FROM scan_discovery_files AS file "
    "JOIN scan_discovery_dirs AS directory ON directory.id=file.directory_id "
    "WHERE file.session_id=? AND file.state IN (0,1) "
    "GROUP BY file.session_id,directory.volume_key"));
  seed.bindValue(0, sessionId);
  if (!seed.exec())
  {
    return fail(seed, errorMessage);
  }
  seed.finish();

  QSqlQuery mark(database);
  mark.prepare(QStringLiteral(
    "UPDATE scan_discovery_active_volume_count_state SET initialized=1,trigger_revision=? "
    "WHERE session_id=?"));
  mark.bindValue(0, kActiveCandidateCounterTriggerRevision);
  mark.bindValue(1, sessionId);
  if (!mark.exec() || mark.numRowsAffected() != 1)
  {
    return fail(mark, errorMessage);
  }
  return true;
}

constexpr int kSpoolVolumeCounterTriggerRevision = 1;

bool ensureSpoolVolumeCounterSchema(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (sessionId <= 0)
  {
    return fail(QStringLiteral("The spooled candidate session is invalid."), errorMessage);
  }

  QSqlQuery initializedProbe(database);
  initializedProbe.prepare(QStringLiteral(
    "SELECT initialized,trigger_revision FROM "
    "scan_discovery_spool_volume_count_state WHERE session_id=?"));
  initializedProbe.bindValue(0, sessionId);
  if (initializedProbe.exec() && initializedProbe.next())
  {
    if (
      initializedProbe.value(0).toInt() != 0
      && initializedProbe.value(1).toInt() >= kSpoolVolumeCounterTriggerRevision)
    {
      return true;
    }
    initializedProbe.finish();
  }

  const auto exec = [&](const QString& sql) {
    QSqlQuery query(database);
    if (!query.exec(sql))
    {
      return fail(query, errorMessage);
    }
    return true;
  };

  if (!exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_spool_volume_counts ("
        "session_id INTEGER NOT NULL,"
        "volume_key BLOB NOT NULL,"
        "spooled_count INTEGER NOT NULL DEFAULT 0 CHECK(spooled_count >= 0),"
        "PRIMARY KEY(session_id,volume_key),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE"
        ") WITHOUT ROWID"))
      || !exec(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_spool_volume_count_state ("
        "session_id INTEGER PRIMARY KEY,"
        "initialized INTEGER NOT NULL DEFAULT 0 CHECK(initialized IN (0,1)),"
        "trigger_revision INTEGER NOT NULL DEFAULT 0,"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE"
        ") WITHOUT ROWID"))
      || !exec(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_discovery_spool_count_insert "
        "AFTER INSERT ON scan_discovery_file_spool "
        "WHEN EXISTS(SELECT 1 FROM scan_discovery_spool_volume_count_state AS s "
        "WHERE s.session_id=NEW.session_id AND s.initialized=1) "
        "BEGIN "
        "INSERT INTO scan_discovery_spool_volume_counts("
        "session_id,volume_key,spooled_count) "
        "SELECT NEW.session_id,d.volume_key,1 "
        "FROM scan_discovery_dirs AS d "
        "WHERE d.id=NEW.directory_id AND d.session_id=NEW.session_id "
        "ON CONFLICT(session_id,volume_key) DO UPDATE SET "
        "spooled_count=spooled_count+1; "
        "END"))
      || !exec(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_discovery_spool_count_update "
        "AFTER UPDATE OF directory_id,session_id ON scan_discovery_file_spool "
        "WHEN OLD.directory_id<>NEW.directory_id OR OLD.session_id<>NEW.session_id "
        "BEGIN "
        "UPDATE scan_discovery_spool_volume_counts SET "
        "spooled_count=MAX(0,spooled_count-1) "
        "WHERE EXISTS(SELECT 1 FROM scan_discovery_spool_volume_count_state AS s "
        "WHERE s.session_id=OLD.session_id AND s.initialized=1) "
        "AND session_id=OLD.session_id AND volume_key=("
        "SELECT d.volume_key FROM scan_discovery_dirs AS d "
        "WHERE d.id=OLD.directory_id AND d.session_id=OLD.session_id); "
        "INSERT INTO scan_discovery_spool_volume_counts("
        "session_id,volume_key,spooled_count) "
        "SELECT NEW.session_id,d.volume_key,1 "
        "FROM scan_discovery_dirs AS d "
        "WHERE EXISTS(SELECT 1 FROM scan_discovery_spool_volume_count_state AS s "
        "WHERE s.session_id=NEW.session_id AND s.initialized=1) "
        "AND d.id=NEW.directory_id AND d.session_id=NEW.session_id "
        "ON CONFLICT(session_id,volume_key) DO UPDATE SET "
        "spooled_count=spooled_count+1; "
        "END"))
      || !exec(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_discovery_spool_count_delete "
        "AFTER DELETE ON scan_discovery_file_spool "
        "WHEN EXISTS(SELECT 1 FROM scan_discovery_spool_volume_count_state AS s "
        "WHERE s.session_id=OLD.session_id AND s.initialized=1) "
        "BEGIN "
        "UPDATE scan_discovery_spool_volume_counts SET "
        "spooled_count=MAX(0,spooled_count-1) "
        "WHERE session_id=OLD.session_id AND volume_key=("
        "SELECT d.volume_key FROM scan_discovery_dirs AS d "
        "WHERE d.id=OLD.directory_id AND d.session_id=OLD.session_id); "
        "END"))
      || !exec(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS "
        "trg_scan_discovery_spool_count_directory_delete_v1 "
        "BEFORE DELETE ON scan_discovery_dirs "
        "WHEN EXISTS(SELECT 1 FROM scan_discovery_spool_volume_count_state AS s "
        "WHERE s.session_id=OLD.session_id AND s.initialized=1) "
        "AND EXISTS(SELECT 1 FROM scan_discovery_spool_volume_counts AS counts "
        "WHERE counts.session_id=OLD.session_id AND counts.volume_key=OLD.volume_key "
        "AND counts.spooled_count>0) "
        "BEGIN "
        "UPDATE scan_discovery_spool_volume_counts SET "
        "spooled_count=MAX(0,spooled_count-COALESCE((SELECT COUNT(*) "
        "FROM scan_discovery_file_spool AS spool WHERE spool.session_id=OLD.session_id "
        "AND spool.directory_id=OLD.id),0)) "
        "WHERE session_id=OLD.session_id AND volume_key=OLD.volume_key; "
        "END")))
  {
    return false;
  }

  QSqlQuery state(database);
  state.prepare(QStringLiteral(
    "INSERT OR IGNORE INTO scan_discovery_spool_volume_count_state(session_id,initialized) "
    "VALUES(?,0)"));
  state.bindValue(0, sessionId);
  if (!state.exec())
  {
    return fail(state, errorMessage);
  }
  state.finish();

  QSqlQuery initialized(database);
  initialized.prepare(QStringLiteral(
    "SELECT initialized,trigger_revision FROM "
    "scan_discovery_spool_volume_count_state WHERE session_id=?"));
  initialized.bindValue(0, sessionId);
  if (!initialized.exec() || !initialized.next())
  {
    return fail(
      initialized.lastError().text().isEmpty()
        ? QStringLiteral("The spooled candidate counter state is unavailable.")
        : initialized.lastError().text(),
      errorMessage);
  }
  const bool alreadyInitialized = initialized.value(0).toBool();
  const int triggerRevision = initialized.value(1).toInt();
  initialized.finish();
  if (alreadyInitialized && triggerRevision >= kSpoolVolumeCounterTriggerRevision)
  {
    return true;
  }

  QSqlQuery reset(database);
  reset.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_spool_volume_counts WHERE session_id=?"));
  reset.bindValue(0, sessionId);
  if (!reset.exec())
  {
    return fail(reset, errorMessage);
  }
  reset.finish();

  QSqlQuery seed(database);
  seed.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_spool_volume_counts(session_id,volume_key,spooled_count) "
    "SELECT spool.session_id,directory.volume_key,COUNT(*) "
    "FROM scan_discovery_file_spool AS spool "
    "JOIN scan_discovery_dirs AS directory ON directory.id=spool.directory_id "
    "WHERE spool.session_id=? GROUP BY spool.session_id,directory.volume_key"));
  seed.bindValue(0, sessionId);
  if (!seed.exec())
  {
    return fail(seed, errorMessage);
  }
  seed.finish();

  QSqlQuery mark(database);
  mark.prepare(QStringLiteral(
    "UPDATE scan_discovery_spool_volume_count_state SET initialized=1,trigger_revision=? "
    "WHERE session_id=?"));
  mark.bindValue(0, kSpoolVolumeCounterTriggerRevision);
  mark.bindValue(1, sessionId);
  if (!mark.exec() || mark.numRowsAffected() != 1)
  {
    return fail(mark, errorMessage);
  }
  return true;
}

std::optional<qint64> nonDeferredSpooledCandidateCount(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (!ensureSpoolVolumeCounterSchema(database, sessionId, errorMessage))
  {
    return std::nullopt;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT COALESCE(SUM(CASE WHEN NOT EXISTS("
        "SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
        "WHERE deferred.session_id=counts.session_id AND deferred.volume_key=counts.volume_key "
        "AND deferred.is_deferred=1) THEN counts.spooled_count ELSE 0 END),0) "
        "FROM scan_discovery_spool_volume_counts AS counts "
        "WHERE counts.session_id=?")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  bool ok = false;
  const qint64 total = query.value(0).toLongLong(&ok);
  if (!ok || total < 0)
  {
    fail(QStringLiteral("The spooled discovery candidate counters are invalid."), errorMessage);
    return std::nullopt;
  }
  return total;
}

// Fallback recovery rebuilds its frontier under a new generation. Preserve
// sparse cloud retry obligations across that rebuild, then bind them only to
// the same rediscovered physical identity. This never preserves old coverage.
bool rebindCloudWorkInTransaction(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  struct Orphan final
  {
    int kind = 0;
    qint64 oldId = 0;
    int scope = 0;
    QByteArray directoryKey;
    QByteArray pathKey;
    QByteArray leafKey;
    QByteArray physicalId;
    int generation = 0;
  };
  QVector<Orphan> orphans;
  QSqlQuery select(database);
  select.prepare(QStringLiteral(
    "SELECT cloud.work_kind,cloud.work_id,cloud.scope_ordinal,cloud.directory_path_key,"
    "cloud.file_path_key,cloud.file_leaf_key,cloud.physical_file_id,session.generation "
    "FROM scan_discovery_cloud_work AS cloud JOIN scan_discovery_sessions AS session "
    "ON session.id=cloud.session_id WHERE cloud.session_id=? AND "
    "((cloud.work_kind=0 AND cloud.file_id IS NULL) OR "
    "(cloud.work_kind=1 AND cloud.directory_id IS NULL))"));
  select.bindValue(0, sessionId);
  if (!select.exec())
    return fail(select, errorMessage);
  while (select.next())
    orphans.push_back({select.value(0).toInt(), select.value(1).toLongLong(),
      select.value(2).toInt(), select.value(3).toByteArray(), select.value(4).toByteArray(),
      select.value(5).toByteArray(), select.value(6).toByteArray(), select.value(7).toInt()});
  if (select.lastError().isValid())
    return fail(select, errorMessage);
  select.finish();
  for (const Orphan& orphan : std::as_const(orphans))
  {
    QSqlQuery directory(database);
    directory.prepare(QStringLiteral(
      "SELECT id,directory_file_id FROM scan_discovery_dirs "
      "WHERE session_id=? AND scope_ordinal=? AND generation=? AND relative_path_key=?"));
    directory.bindValue(0, sessionId);
    directory.bindValue(1, orphan.scope);
    directory.bindValue(2, orphan.generation);
    directory.bindValue(3, orphan.directoryKey);
    if (!directory.exec())
      return fail(directory, errorMessage);
    qint64 directoryId = 0;
    qint64 workId = 0;
    QByteArray physicalId;
    if (directory.next())
    {
      directoryId = directory.value(0).toLongLong();
      if (orphan.kind == 1)
      {
        workId = directoryId;
        physicalId = directory.value(1).toByteArray();
      }
    }
    directory.finish();
    bool stillSpooled = false;
    if (orphan.kind == 0 && directoryId > 0)
    {
      QStringList identities;
      QStringList spoolIdentities;
      if (!orphan.leafKey.isEmpty())
      {
        identities.push_back(QStringLiteral("(leaf_key IS NOT NULL AND length(leaf_key)>0 AND leaf_key=?)"));
        spoolIdentities.push_back(QStringLiteral("(entry_kind=0 AND entry_key=?)"));
      }
      if (!orphan.pathKey.isEmpty())
      {
        identities.push_back(QStringLiteral("(path_key IS NOT NULL AND length(path_key)>0 AND path_key=?)"));
        spoolIdentities.push_back(QStringLiteral("(entry_kind=1 AND entry_key=?)"));
      }
      const QString identity = QStringLiteral("(") + identities.join(QStringLiteral(" OR ")) + QLatin1Char(')');
      const QString spoolIdentity =
        QStringLiteral("(") + spoolIdentities.join(QStringLiteral(" OR ")) + QLatin1Char(')');
      const auto bindPathIdentity = [&](QSqlQuery& query) {
        query.bindValue(0, sessionId);
        query.bindValue(1, directoryId);
        int index = 2;
        if (!orphan.leafKey.isEmpty())
          query.bindValue(index++, orphan.leafKey);
        if (!orphan.pathKey.isEmpty())
          query.bindValue(index, orphan.pathKey);
      };
      QSqlQuery file(database);
      file.prepare(QStringLiteral("SELECT id,file_id FROM scan_discovery_files "
        "WHERE session_id=? AND directory_id=? AND ") + identity);
      bindPathIdentity(file);
      if (!file.exec())
        return fail(file, errorMessage);
      if (file.next())
      {
        workId = file.value(0).toLongLong();
        physicalId = file.value(1).toByteArray();
      }
      file.finish();
      if (workId == 0)
      {
        QSqlQuery spool(database);
        spool.prepare(QStringLiteral("SELECT 1 FROM scan_discovery_file_spool "
          "WHERE session_id=? AND directory_id=? AND ") + spoolIdentity + QStringLiteral(" LIMIT 1"));
        bindPathIdentity(spool);
        if (!spool.exec())
          return fail(spool, errorMessage);
        stillSpooled = spool.next();
      }
    }
    if (stillSpooled)
      continue;
    if (workId == 0)
    {
      // Absence is authoritative only after fresh scope traversal has ended.
      // Until then a not-yet-rediscovered marker remains visible and pending.
      QSqlQuery unfinished(database);
      unfinished.prepare(QStringLiteral(
        "SELECT 1 FROM scan_discovery_dirs WHERE session_id=? AND scope_ordinal=? "
        "AND (state IN(0,1) OR error<>'') LIMIT 1"));
      unfinished.bindValue(0, sessionId);
      unfinished.bindValue(1, orphan.scope);
      if (!unfinished.exec())
        return fail(unfinished, errorMessage);
      if (unfinished.next())
        continue;
    }
    if (workId == 0 || physicalId != orphan.physicalId)
    {
      QSqlQuery remove(database);
      remove.prepare(QStringLiteral("DELETE FROM scan_discovery_cloud_work "
        "WHERE session_id=? AND work_kind=? AND work_id=?"));
      remove.bindValue(0, sessionId);
      remove.bindValue(1, orphan.kind);
      remove.bindValue(2, orphan.oldId);
      if (!remove.exec())
        return fail(remove, errorMessage);
      continue;
    }
    QSqlQuery bind(database);
    bind.prepare(QStringLiteral(
      "UPDATE scan_discovery_cloud_work SET work_id=?,%1=?,generation=?,"
      "attempt_token=randomblob(16),lease_token=NULL,rediscovery_required=0 "
      "WHERE session_id=? AND work_kind=? AND work_id=?")
        .arg(orphan.kind == 0 ? QStringLiteral("file_id") : QStringLiteral("directory_id")));
    bind.bindValue(0, workId);
    bind.bindValue(1, workId);
    bind.bindValue(2, orphan.generation);
    bind.bindValue(3, sessionId);
    bind.bindValue(4, orphan.kind);
    bind.bindValue(5, orphan.oldId);
    if (!bind.exec())
      return fail(bind, errorMessage);
    if (orphan.kind == 1)
    {
      QSqlQuery mark(database);
      mark.prepare(QStringLiteral("UPDATE scan_discovery_dirs SET cloud_backed=1 WHERE id=?"));
      mark.bindValue(0, workId);
      if (!mark.exec())
        return fail(mark, errorMessage);
    }
  }
  return true;
}

// `attentionReason` is archived as an IncompleteTraversal issue unless a
// failed walk (`traversalFailed`) still has automatic retries left.
bool finishLeasedDirectoryEnumeration(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  const QString& attentionReason,
  const QString& sessionAttentionError,
  const bool traversalFailed,
  QString* errorMessage,
  DirectoryEnumerationFinishResult* result)
{
  if (result != nullptr)
  {
    *result = {};
  }
  if (
    leasedDirectory.id <= 0 || leasedDirectory.sessionId <= 0
    || leasedDirectory.leaseToken.isEmpty())
  {
    return fail(QStringLiteral("The completed directory lease is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  // The retry budget is read from the leased row itself, inside this
  // transaction, so it counts every earlier failed walk of the directory.
  int traversalRetriesUsed = 0;
  if (traversalFailed)
  {
    QSqlQuery retries(database);
    retries.prepare(QStringLiteral(
      "SELECT traversal_retry_count FROM scan_discovery_dirs "
      "WHERE id = ? AND session_id = ? AND state = 1 AND lease_token = ?"));
    retries.bindValue(0, leasedDirectory.id);
    retries.bindValue(1, leasedDirectory.sessionId);
    retries.bindValue(2, leasedDirectory.leaseToken);
    if (!retries.exec())
    {
      return rollback(database, retries, errorMessage);
    }
    if (!retries.next())
    {
      return rollback(
        database, QStringLiteral("The completed directory lease was lost."), errorMessage);
    }
    traversalRetriesUsed = qMax(0, retries.value(0).toInt());
  }
  const bool retryScheduled =
    traversalFailed && traversalRetriesUsed < kMaximumDirectoryTraversalRetries;
  const QString trimmedAttentionReason =
    retryScheduled ? QString{} : attentionReason.trimmed();
  const QString durableAttentionReason =
    retryScheduled
      ? directoryTraversalRetryPendingMarker()
      : (trimmedAttentionReason.isEmpty()
           ? QStringLiteral("")
           : (terminalPartialEnumerationPrefix() + trimmedAttentionReason).left(512));
  QSqlQuery update(database);
  update.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET state = 2, lease_token = NULL, error = ?, "
    "traversal_retry_count = traversal_retry_count + ?, "
    "pending_file_jobs = (SELECT COUNT(*) FROM scan_discovery_files "
    "WHERE directory_id = ? AND state IN (0, 1)) + "
    "(SELECT COUNT(*) FROM scan_discovery_file_spool "
    "WHERE session_id = ? AND directory_id = ?) "
    "WHERE id = ? AND session_id = ? AND state = 1 AND lease_token = ?"));
  update.bindValue(0, durableAttentionReason);
  update.bindValue(1, retryScheduled ? 1 : 0);
  update.bindValue(2, leasedDirectory.id);
  update.bindValue(3, leasedDirectory.sessionId);
  update.bindValue(4, leasedDirectory.id);
  update.bindValue(5, leasedDirectory.id);
  update.bindValue(6, leasedDirectory.sessionId);
  update.bindValue(7, leasedDirectory.leaseToken);
  if (!update.exec() || update.numRowsAffected() != 1)
  {
    rollback(
      database,
      update.lastError().text().isEmpty()
        ? QStringLiteral("The completed directory lease was lost.")
        : update.lastError().text(),
      errorMessage);
    return false;
  }
  if (!enqueueDirectoryCompletionCandidate(
        database, leasedDirectory.sessionId, leasedDirectory.id, errorMessage))
  {
    database.rollback();
    return false;
  }
  const auto completion = drainDirectoryCompletionQueueInTransaction(
    database, leasedDirectory.sessionId, kDirectoryCompletionBatchSize, errorMessage);
  if (!completion.has_value())
  {
    database.rollback();
    return false;
  }
  if (retryScheduled)
  {
    // Not an issue and not partial coverage: the directory is simply pending
    // again, now or once its own dependent work settles.  Earlier issues for
    // the path stay as they are until a walk actually completes.
    QSqlQuery requeued(database);
    requeued.prepare(QStringLiteral(
      "SELECT state FROM scan_discovery_dirs WHERE id = ? AND session_id = ?"));
    requeued.bindValue(0, leasedDirectory.id);
    requeued.bindValue(1, leasedDirectory.sessionId);
    if (!requeued.exec() || !requeued.next())
    {
      return rollback(
        database,
        requeued.lastError().text().isEmpty()
          ? QStringLiteral("The retried directory row was lost.")
          : requeued.lastError().text(),
        errorMessage);
    }
    if (result != nullptr)
    {
      result->traversalRetryScheduled = true;
      result->requeuedImmediately =
        requeued.value(0).toInt() == static_cast<int>(DiscoveryDirectoryState::Pending);
      result->traversalRetryAttempt = traversalRetriesUsed + 1;
    }
  }
  else if (!durableAttentionReason.isEmpty())
  {
    if (!upsertDirectoryIssue(
          database,
          leasedDirectory,
          DirectoryIssueReasonCategory::IncompleteTraversal,
          trimmedAttentionReason,
          errorMessage))
    {
      database.rollback();
      return false;
    }
    QSqlQuery session(database);
    session.prepare(QStringLiteral(
      "UPDATE scan_discovery_sessions SET state = 4, coverage_state = 0, completed_ms = NULL, "
      "updated_ms = ?, error = ? WHERE id = ? AND state <> 6"));
    session.bindValue(0, nowMs());
    session.bindValue(1, sessionAttentionError);
    session.bindValue(2, leasedDirectory.sessionId);
    if (!session.exec() || session.numRowsAffected() != 1)
    {
      return rollback(
        database,
        session.lastError().text().isEmpty()
          ? QStringLiteral("The partial directory warning could not be recorded.")
          : session.lastError().text(),
        errorMessage);
    }
    if (result != nullptr)
    {
      result->issueRecorded = true;
    }
  }
  else
  {
    // A successful strict enumeration is the only point at which a previous
    // safe-reopen issue can be considered resolved.  Keep the row as history
    // while removing it from the authoritative active count.
    QSqlQuery resolved(database);
    resolved.prepare(QStringLiteral(
      "UPDATE scan_directory_issues SET resolution = 1, resolved_ms = ? "
      "WHERE session_id = ? AND scope_ordinal = ? AND directory_path_key = ? "
      "AND resolution = 0"));
    resolved.bindValue(0, nowMs());
    resolved.bindValue(1, leasedDirectory.sessionId);
    resolved.bindValue(2, leasedDirectory.scopeOrdinal);
    resolved.bindValue(3, leasedDirectory.relativePathKey);
    if (!resolved.exec())
    {
      return rollback(database, resolved, errorMessage);
    }
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  if (result != nullptr)
    result->completedDirectoryIds = completion->completedDirectoryIds;
  return true;
}

// Removes one leased frontier row inside the caller's transaction.  Deleting
// the row cascades its child directories and file/spool/completion rows.  If
// this was the last child, the proven parent is queued so the ordinary bounded
// completion drain can retire it too.  A pristine row (no child directories,
// file or spool rows) carries no candidate membership, so the session plan
// stays exact unless the caller asks for unconditional invalidation.
bool retireLeasedDirectoryInTransaction(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  const bool alwaysInvalidatePlan,
  const QString& lostLeaseMessage,
  QString* errorMessage)
{
  QSqlQuery parent(database);
  parent.prepare(QStringLiteral(
    "SELECT parent_directory_id, "
    "EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
    "WHERE child.parent_directory_id=dirs.id) "
    "OR EXISTS(SELECT 1 FROM scan_discovery_files AS file WHERE file.directory_id=dirs.id) "
    "OR EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
    "WHERE spool.session_id=dirs.session_id AND spool.directory_id=dirs.id) "
    "FROM scan_discovery_dirs AS dirs "
    "WHERE dirs.id=? AND dirs.session_id=? AND dirs.state=1 AND dirs.lease_token=?"));
  parent.bindValue(0, leasedDirectory.id);
  parent.bindValue(1, leasedDirectory.sessionId);
  parent.bindValue(2, leasedDirectory.leaseToken);
  if (!parent.exec() || !parent.next())
  {
    return fail(
      parent.lastError().text().isEmpty() ? lostLeaseMessage : parent.lastError().text(),
      errorMessage);
  }
  const qint64 parentDirectoryId = parent.value(0).isNull() ? 0 : parent.value(0).toLongLong();
  const bool hasDependentRows = parent.value(1).toBool();
  parent.finish();

  QSqlQuery remove(database);
  remove.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_dirs "
    "WHERE id=? AND session_id=? AND state=1 AND lease_token=?"));
  remove.bindValue(0, leasedDirectory.id);
  remove.bindValue(1, leasedDirectory.sessionId);
  remove.bindValue(2, leasedDirectory.leaseToken);
  if (!remove.exec() || remove.numRowsAffected() != 1)
  {
    return fail(
      remove.lastError().text().isEmpty() ? lostLeaseMessage : remove.lastError().text(),
      errorMessage);
  }
  if (
    parentDirectoryId > 0
    && !enqueueDirectoryCompletionCandidate(
      database, leasedDirectory.sessionId, parentDirectoryId, errorMessage))
  {
    return false;
  }
  if (
    (alwaysInvalidatePlan || hasDependentRows)
    && !invalidateDiscoveryCandidatePlanInTransaction(
      database, leasedDirectory.sessionId, errorMessage))
  {
    return false;
  }
  return true;
}

}  // namespace

std::optional<DiscoveryActiveCandidateCounts> DurableScanState::activeCandidateCounts(
  const QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The active candidate capacity request is invalid."), errorMessage);
    return std::nullopt;
  }
  // This read is called for every bounded lease.  The counter table is
  // initialized lazily on first use, then maintained by triggers, so
  // the hot path visits only the small volume/admission set rather than the
  // complete discovery-files index.
  QSqlDatabase writableDatabase = database;
  if (!ensureActiveCandidateCounterSchema(writableDatabase, sessionId, errorMessage))
  {
    return std::nullopt;
  }
  QSqlQuery query(writableDatabase);
  query.prepare(QStringLiteral(
    "SELECT "
    "COALESCE(SUM(CASE WHEN NOT EXISTS("
    "SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
    "WHERE deferred.session_id=counts.session_id AND deferred.volume_key=counts.volume_key "
    "AND deferred.is_deferred=1) THEN counts.pending_count ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN NOT EXISTS("
    "SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
    "WHERE deferred.session_id=counts.session_id AND deferred.volume_key=counts.volume_key "
    "AND deferred.is_deferred=1) THEN counts.leased_count ELSE 0 END),0) "
    "FROM scan_discovery_active_volume_counts AS counts "
    "WHERE counts.session_id=?"));
  query.bindValue(0, sessionId);
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  const qint64 pending = query.value(0).toLongLong();
  const qint64 leased = query.value(1).toLongLong();
  query.finish();
  QSqlQuery parked(database);
  parked.prepare(QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_cloud_work AS cloud "
    "JOIN scan_discovery_files AS file ON file.id=cloud.work_id "
    "AND file.session_id=cloud.session_id AND file.state=0 "
    "JOIN scan_discovery_dirs AS directory ON directory.id=file.directory_id "
    "WHERE cloud.session_id=? AND cloud.work_kind=0 "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
    "WHERE deferred.session_id=cloud.session_id AND deferred.volume_key=directory.volume_key "
    "AND deferred.is_deferred=1)"));
  parked.bindValue(0, sessionId);
  if (!parked.exec() || !parked.next())
  {
    fail(parked, errorMessage);
    return std::nullopt;
  }
  return DiscoveryActiveCandidateCounts{
    .pending = qMax<qint64>(0, pending - parked.value(0).toLongLong()),
    .leased = leased,
  };
}

std::optional<qint64> DurableScanState::spooledCandidateCount(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The spooled candidate count request is invalid."), errorMessage);
    return std::nullopt;
  }
  return nonDeferredSpooledCandidateCount(database, sessionId, errorMessage);
}

std::optional<DiscoverySuccessorWork> DurableScanState::successorWork(
  const QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (sessionId <= 0)
  {
    return std::nullopt;
  }

  // Never seed the counter table from this admission probe. A missing or
  // stale marker is an unavailable proof, not permission to scan the entire
  // discovery frontier while Head is waiting to publish.
  QSqlQuery marker(database);
  if (!marker.prepare(QStringLiteral(
        "SELECT initialized,trigger_revision FROM "
        "scan_discovery_active_volume_count_state WHERE session_id=?")))
  {
    return std::nullopt;
  }
  marker.bindValue(0, sessionId);
  const bool markerReady = marker.exec() && marker.next()
                           && marker.value(0).toInt() != 0
                           && marker.value(1).toInt() >= kActiveCandidateCounterTriggerRevision;
  marker.finish();
  if (!markerReady)
  {
    return std::nullopt;
  }

  QSqlQuery counts(database);
  if (!counts.prepare(QStringLiteral(
        "SELECT "
        "COALESCE(SUM(CASE WHEN NOT EXISTS("
        "SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
        "WHERE deferred.session_id=counts.session_id AND deferred.volume_key=counts.volume_key "
        "AND deferred.is_deferred=1) THEN counts.pending_count ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN NOT EXISTS("
        "SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
        "WHERE deferred.session_id=counts.session_id AND deferred.volume_key=counts.volume_key "
        "AND deferred.is_deferred=1) THEN counts.leased_count ELSE 0 END),0) "
        "FROM scan_discovery_active_volume_counts AS counts "
        "WHERE counts.session_id=?")))
  {
    fail(counts, errorMessage);
    return std::nullopt;
  }
  counts.bindValue(0, sessionId);
  if (!counts.exec() || !counts.next())
  {
    fail(counts, errorMessage);
    return std::nullopt;
  }
  bool pendingOk = false;
  bool leasedOk = false;
  qint64 pending = counts.value(0).toLongLong(&pendingOk);
  const qint64 leased = counts.value(1).toLongLong(&leasedOk);
  if (!pendingOk || !leasedOk || pending < 0 || leased < 0)
  {
    fail(QStringLiteral("The active discovery successor counters are invalid."), errorMessage);
    return std::nullopt;
  }
  counts.finish();
  QSqlQuery delayed(database);
  delayed.prepare(QStringLiteral(
    "SELECT COUNT(*) FROM scan_discovery_cloud_work AS cloud "
    "JOIN scan_discovery_files AS file ON file.id=cloud.work_id "
    "AND file.session_id=cloud.session_id AND file.state=0 "
    "JOIN scan_discovery_dirs AS directory ON directory.id=file.directory_id "
    "WHERE cloud.session_id=? AND cloud.work_kind=0 AND cloud.next_retry_ms>? "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
    "WHERE deferred.session_id=cloud.session_id AND deferred.volume_key=directory.volume_key "
    "AND deferred.is_deferred=1)"));
  delayed.bindValue(0, sessionId);
  delayed.bindValue(1, nowMs());
  if (!delayed.exec() || !delayed.next())
  {
    fail(delayed, errorMessage);
    return std::nullopt;
  }
  pending = qMax<qint64>(0, pending - delayed.value(0).toLongLong());

  // Any eligible pending row is already beyond the sealed Head lease prefix;
  // avoid touching the overflow spool at all on this common path.
  if (pending > 0)
  {
    return DiscoverySuccessorWork{
      .activePending = pending,
      .activeLeased = leased,
      .privateSpool = false,
    };
  }

  // Inspect only a bounded, session-keyed spool prefix.  A page larger than
  // the bound with no eligible row is deliberately inconclusive: all of the
  // first rows may belong to deferred/finished directories while a later row
  // is actionable. The caller then defers Prepared admission and retries at a
  // later Head boundary instead of turning this into an unbounded scan.
  constexpr int kSuccessorSpoolProbeRows = 256;
  QSqlQuery spool(database);
  if (!spool.prepare(QStringLiteral(
        "SELECT spool.directory_id "
        "FROM scan_discovery_file_spool AS spool "
        "WHERE spool.session_id=? "
        "ORDER BY spool.directory_id,spool.entry_kind,spool.entry_key LIMIT ?")))
  {
    fail(spool, errorMessage);
    return std::nullopt;
  }
  spool.bindValue(0, sessionId);
  spool.bindValue(1, kSuccessorSpoolProbeRows + 1);
  if (!spool.exec())
  {
    fail(spool, errorMessage);
    return std::nullopt;
  }

  QVector<qint64> directoryIds;
  directoryIds.reserve(kSuccessorSpoolProbeRows + 1);
  while (spool.next())
  {
    directoryIds.push_back(spool.value(0).toLongLong());
  }
  if (spool.lastError().isValid())
  {
    fail(spool, errorMessage);
    return std::nullopt;
  }

  bool eligibleSpool = false;
  QSet<qint64> checkedDirectories;
  for (const qint64 directoryId : std::as_const(directoryIds))
  {
    if (checkedDirectories.contains(directoryId))
    {
      continue;
    }
    checkedDirectories.insert(directoryId);
    QSqlQuery directory(database);
    if (!directory.prepare(QStringLiteral(
          "SELECT volume_key,state,pending_file_jobs FROM scan_discovery_dirs "
          "WHERE id=? AND session_id=?")))
    {
      fail(directory, errorMessage);
      return std::nullopt;
    }
    directory.bindValue(0, directoryId);
    directory.bindValue(1, sessionId);
    if (!directory.exec())
    {
      fail(directory, errorMessage);
      return std::nullopt;
    }
    if (!directory.next())
    {
      directory.finish();
      continue;
    }
    const QByteArray volumeKey = directory.value(0).toByteArray();
    const int state = directory.value(1).toInt();
    const qint64 pendingFileJobs = directory.value(2).toLongLong();
    const bool promotable = state == 1
                            || ((state == 0 || state == 2) && pendingFileJobs > 0);
    directory.finish();
    if (!promotable)
    {
      continue;
    }
    QSqlQuery deferral(database);
    if (!deferral.prepare(QStringLiteral(
          "SELECT 1 FROM scan_discovery_volume_deferrals "
          "WHERE session_id=? AND volume_key=? AND is_deferred=1 LIMIT 1")))
    {
      fail(deferral, errorMessage);
      return std::nullopt;
    }
    deferral.bindValue(0, sessionId);
    deferral.bindValue(1, volumeKey);
    if (!deferral.exec())
    {
      fail(deferral, errorMessage);
      return std::nullopt;
    }
    if (!deferral.next())
    {
      deferral.finish();
      eligibleSpool = true;
      break;
    }
    deferral.finish();
  }
  if (eligibleSpool)
  {
    return DiscoverySuccessorWork{
      .activePending = pending,
      .activeLeased = leased,
      .privateSpool = true,
    };
  }
  if (directoryIds.size() > kSuccessorSpoolProbeRows)
  {
    // Do not claim a negative proof after inspecting only a prefix.
    return std::nullopt;
  }
  return DiscoverySuccessorWork{
    .activePending = pending,
    .activeLeased = leased,
    .privateSpool = false,
  };
}

std::optional<DiscoveryOutstandingWork> DurableScanState::outstandingWork(
  const QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The outstanding discovery-work request is invalid."), errorMessage);
    return std::nullopt;
  }
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "SELECT "
    "EXISTS(SELECT 1 FROM scan_discovery_dirs "
    "WHERE session_id=? AND state<>3 LIMIT 1),"
    "EXISTS(SELECT 1 FROM scan_directory_completion_queue "
    "WHERE session_id=? LIMIT 1),"
    "EXISTS(SELECT 1 FROM scan_discovery_files "
    "WHERE session_id=? AND state IN(0,1) LIMIT 1),"
    "EXISTS(SELECT 1 FROM scan_discovery_file_spool "
    "WHERE session_id=? LIMIT 1),"
    "EXISTS(SELECT 1 FROM scan_change_queue "
    "WHERE session_id=? AND state=0 LIMIT 1)"));
  for (int bindIndex = 0; bindIndex < 5; ++bindIndex)
  {
    query.bindValue(bindIndex, sessionId);
  }
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return DiscoveryOutstandingWork{
    .directories = query.value(0).toBool(),
    .completionQueue = query.value(1).toBool(),
    .files = query.value(2).toBool(),
    .privateSpool = query.value(3).toBool(),
    .changes = query.value(4).toBool(),
  };
}

std::optional<bool> DurableScanState::onlyDeferredVolumeWorkRemains(
  const QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The deferred-volume frontier request is invalid."), errorMessage);
    return std::nullopt;
  }
  QSqlQuery query(database);
  // The completion and change queues are not volume-scoped here: either one
  // is foreground work that remains actionable, so it keeps the frontier open.
  query.prepare(QStringLiteral(
    "SELECT "
    "EXISTS(SELECT 1 FROM scan_discovery_volume_deferrals "
    "WHERE session_id=? AND is_deferred=1 LIMIT 1),"
    "EXISTS(SELECT 1 FROM scan_directory_completion_queue "
    "WHERE session_id=? LIMIT 1),"
    "EXISTS(SELECT 1 FROM scan_change_queue "
    "WHERE session_id=? AND state=0 LIMIT 1),"
    "EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume "
    "WHERE volume.session_id=? AND NOT EXISTS("
    "SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
    "WHERE deferred.session_id=volume.session_id AND deferred.volume_key=volume.volume_key "
    "AND deferred.is_deferred=1) AND EXISTS("
    "SELECT 1 FROM scan_discovery_dirs AS directory "
    "INDEXED BY idx_scan_discovery_dirs_volume "
    "WHERE directory.session_id=volume.session_id "
    "AND directory.volume_key=volume.volume_key AND directory.state IN (0,1,2)))"));
  for (int bindIndex = 0; bindIndex < 4; ++bindIndex)
  {
    query.bindValue(bindIndex, sessionId);
  }
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  const bool deferredVolume = query.value(0).toBool();
  const bool actionableWork =
    query.value(1).toBool() || query.value(2).toBool() || query.value(3).toBool();
  return deferredVolume && !actionableWork;
}

bool DurableScanState::beginCloudAttempt(
  QSqlDatabase& database, const CloudWorkKind kind, const qint64 sessionId,
  const qint64 workId, const QByteArray& attemptToken, QString* errorMessage)
{
  if (sessionId <= 0 || workId <= 0 || attemptToken.isEmpty()
      || (kind != CloudWorkKind::File && kind != CloudWorkKind::Directory))
    return fail(QStringLiteral("The cloud attempt identity is invalid."), errorMessage);
  if (!database.transaction())
    return fail(database.lastError().text(), errorMessage);
  bool resumable = false;
  if (!sessionIsResumable(database, sessionId, &resumable, errorMessage) || !resumable)
    return rollback(database, QStringLiteral("The cloud discovery session is not resumable."), errorMessage);
  const bool directory = kind == CloudWorkKind::Directory;
  QSqlQuery insert(database);
  insert.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_cloud_work("
    "session_id,work_kind,work_id,file_id,directory_id,scope_ordinal,directory_path_key,"
    "file_path_key,file_leaf_key,generation,physical_file_id,"
    "lease_token,attempt_token) SELECT work.session_id,?,work.id,%1,owner.scope_ordinal,"
    "owner.relative_path_key,%5,session.generation,"
    "work.%2,%3,? FROM %4 AS work "
    "JOIN scan_discovery_dirs AS owner ON owner.id=%6 AND owner.session_id=work.session_id "
    "JOIN scan_discovery_sessions AS session ON session.id=work.session_id "
    "WHERE work.session_id=? AND work.id=? AND work.state=1 "
    "ON CONFLICT(session_id,work_kind,work_id) DO UPDATE SET "
    "retry_count=CASE WHEN generation=excluded.generation "
    "AND physical_file_id=excluded.physical_file_id THEN retry_count ELSE 0 END,"
    "generation=excluded.generation,physical_file_id=excluded.physical_file_id,"
    "lease_token=excluded.lease_token,attempt_token=excluded.attempt_token,next_retry_ms=0")
      .arg(directory ? QStringLiteral("NULL,work.id") : QStringLiteral("work.id,NULL"),
           directory ? QStringLiteral("directory_file_id") : QStringLiteral("file_id"),
           directory ? QStringLiteral("work.lease_token") : QStringLiteral("NULL"),
           directory ? QStringLiteral("scan_discovery_dirs") : QStringLiteral("scan_discovery_files"),
           directory ? QStringLiteral("NULL,NULL") : QStringLiteral("work.path_key,work.leaf_key"),
           directory ? QStringLiteral("work.id") : QStringLiteral("work.directory_id")));
  insert.bindValue(0, static_cast<int>(kind));
  insert.bindValue(1, attemptToken);
  insert.bindValue(2, sessionId);
  insert.bindValue(3, workId);
  if (!insert.exec() || insert.numRowsAffected() != 1)
    return rollback(database, insert.lastError().isValid() ? insert.lastError().text()
      : QStringLiteral("The cloud discovery lease was lost."), errorMessage);
  if (!directory)
  {
    QSqlQuery name(database);
    name.prepare(QStringLiteral("SELECT relative_path FROM scan_discovery_files "
      "WHERE id=? AND leaf_key IS NULL"));
    name.bindValue(0, workId);
    if (!name.exec())
      return rollback(database, name, errorMessage);
    if (name.next())
    {
      const QString relative = name.value(0).toString();
      const auto leaf = compactDiscoveryLeafName(QStringView(relative));
      const auto key = leaf ? compactDiscoveryLeafKey(QStringView(*leaf)) : std::optional<QByteArray>{};
      if (key)
      {
        QSqlQuery stableLeaf(database);
        stableLeaf.prepare(QStringLiteral("UPDATE scan_discovery_cloud_work SET file_leaf_key=? "
          "WHERE session_id=? AND work_kind=0 AND work_id=?"));
        stableLeaf.bindValue(0, *key);
        stableLeaf.bindValue(1, sessionId);
        stableLeaf.bindValue(2, workId);
        if (!stableLeaf.exec())
          return rollback(database, stableLeaf, errorMessage);
      }
    }
  }
  if (directory)
  {
    QSqlQuery mark(database);
    mark.prepare(QStringLiteral("UPDATE scan_discovery_dirs SET cloud_backed=1 WHERE id=? AND session_id=?"));
    mark.bindValue(0, workId);
    mark.bindValue(1, sessionId);
    if (!mark.exec())
      return rollback(database, mark, errorMessage);
  }
  if (!database.commit())
    return rollback(database, database.lastError().text(), errorMessage);
  return true;
}

std::optional<bool> DurableScanState::cloudAttemptIsCurrent(
  const QSqlDatabase& database, const CloudWorkKind kind, const qint64 sessionId,
  const qint64 workId, const QByteArray& attemptToken, QString* errorMessage)
{
  const bool directory = kind == CloudWorkKind::Directory;
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "SELECT 1 FROM scan_discovery_cloud_work AS cloud "
    "JOIN scan_discovery_sessions AS session ON session.id=cloud.session_id "
    "JOIN %1 AS work ON work.session_id=cloud.session_id AND work.id=cloud.work_id "
    "WHERE cloud.session_id=? AND cloud.work_kind=? AND cloud.work_id=? "
    "AND cloud.attempt_token=? AND cloud.next_retry_ms=0 AND work.state=1 "
    "AND session.generation=cloud.generation AND session.state<>6 "
    "AND work.%2=cloud.physical_file_id %3")
      .arg(directory ? QStringLiteral("scan_discovery_dirs") : QStringLiteral("scan_discovery_files"),
           directory ? QStringLiteral("directory_file_id") : QStringLiteral("file_id"),
           directory ? QStringLiteral("AND work.lease_token=cloud.lease_token") : QString{}));
  query.bindValue(0, sessionId);
  query.bindValue(1, static_cast<int>(kind));
  query.bindValue(2, workId);
  query.bindValue(3, attemptToken);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  const bool current = query.next();
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return current;
}

bool DurableScanState::postponeCloudAttempt(
  QSqlDatabase& database, const CloudWorkKind kind, const qint64 sessionId,
  const qint64 workId, const QByteArray& attemptToken, const QString& reason,
  QString* errorMessage, const qint64 timestampMs, const bool rediscoveryRequired)
{
  if (!database.transaction())
    return fail(database.lastError().text(), errorMessage);
  const auto current = cloudAttemptIsCurrent(database, kind, sessionId, workId, attemptToken, errorMessage);
  if (!current.value_or(false))
    return rollback(database, QStringLiteral("The cloud attempt is no longer current."), errorMessage);
  const qint64 timestamp = timestampMs > 0 ? timestampMs : nowMs();
  QSqlQuery postpone(database);
  postpone.prepare(QStringLiteral(
    "UPDATE scan_discovery_cloud_work SET "
    "next_retry_ms=?+CASE retry_count WHEN 0 THEN 30000 WHEN 1 THEN 60000 "
    "WHEN 2 THEN 120000 WHEN 3 THEN 240000 ELSE 300000 END,"
    "retry_count=MIN(retry_count+1,2147483647),reason=?,"
    "rediscovery_required=MAX(rediscovery_required,?) "
    "WHERE session_id=? AND work_kind=? AND work_id=? AND attempt_token=?"));
  postpone.bindValue(0, timestamp);
  postpone.bindValue(1, reason.left(512).isEmpty() ? QStringLiteral("Cloud operation made no progress.") : reason.left(512));
  postpone.bindValue(2, rediscoveryRequired);
  postpone.bindValue(3, sessionId);
  postpone.bindValue(4, static_cast<int>(kind));
  postpone.bindValue(5, workId);
  postpone.bindValue(6, attemptToken);
  if (!postpone.exec() || postpone.numRowsAffected() != 1)
    return rollback(database, postpone, errorMessage);
  QSqlQuery pending(database);
  pending.prepare(kind == CloudWorkKind::Directory
    ? QStringLiteral("UPDATE scan_discovery_dirs SET state=0,lease_token=NULL "
                     "WHERE session_id=? AND id=? AND state=1")
    : QStringLiteral("UPDATE scan_discovery_files SET state=0 "
                     "WHERE session_id=? AND id=? AND state=1"));
  pending.bindValue(0, sessionId);
  pending.bindValue(1, workId);
  if (!pending.exec() || pending.numRowsAffected() != 1)
    return rollback(database, pending, errorMessage);
  if (!database.commit())
    return rollback(database, database.lastError().text(), errorMessage);
  return true;
}

bool DurableScanState::finishCloudAttempt(
  QSqlDatabase& database, const CloudWorkKind kind, const qint64 sessionId,
  const qint64 workId, const QByteArray& attemptToken, QString* errorMessage)
{
  if (!database.transaction())
    return fail(database.lastError().text(), errorMessage);
  const auto current = cloudAttemptIsCurrent(database, kind, sessionId, workId, attemptToken, errorMessage);
  if (!current.value_or(false))
    return rollback(database, QStringLiteral("The cloud attempt is no longer current."), errorMessage);
  QSqlQuery clear(database);
  clear.prepare(QStringLiteral("DELETE FROM scan_discovery_cloud_work "
    "WHERE session_id=? AND work_kind=? AND work_id=? AND attempt_token=?"));
  clear.bindValue(0, sessionId);
  clear.bindValue(1, static_cast<int>(kind));
  clear.bindValue(2, workId);
  clear.bindValue(3, attemptToken);
  if (!clear.exec() || clear.numRowsAffected() != 1)
    return rollback(database, clear, errorMessage);
  if (!database.commit())
    return rollback(database, database.lastError().text(), errorMessage);
  return true;
}

std::optional<CloudPendingSummary> DurableScanState::cloudPendingSummary(
  const QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "SELECT COALESCE(SUM(work_kind=0),0),COALESCE(SUM(work_kind=1),0),"
    "COALESCE(MIN(NULLIF(next_retry_ms,0)),0) FROM scan_discovery_cloud_work WHERE session_id=?"));
  query.bindValue(0, sessionId);
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return CloudPendingSummary{.files=query.value(0).toLongLong(),
    .directories=query.value(1).toLongLong(), .nextRetryMs=query.value(2).toLongLong()};
}

std::optional<DiscoveryDirectory> DurableScanState::leaseNextDirectory(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& leaseToken,
  QString* errorMessage,
  bool* activeCandidateCapacityReached,
  const bool allowPrefetchBeyondActiveCapacity,
  const qint64 maximumSpooledDiscoveryFiles,
  const qint64 volumeSoftSpooledFiles)
{
  if (activeCandidateCapacityReached != nullptr)
  {
    *activeCandidateCapacityReached = false;
  }
  if (sessionId <= 0 || leaseToken.isEmpty())
  {
    fail(QStringLiteral("The directory lease request is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  bool resumable = false;
  if (!sessionIsResumable(database, sessionId, &resumable, errorMessage))
  {
    database.rollback();
    return std::nullopt;
  }
  if (!resumable)
  {
    database.rollback();
    return std::nullopt;
  }
  const std::optional<DiscoveryActiveCandidateCounts> capacity =
    rebindCloudWorkInTransaction(database, sessionId, errorMessage)
      ? activeCandidateCounts(database, sessionId, errorMessage) : std::nullopt;
  if (!capacity.has_value())
  {
    database.rollback();
    return std::nullopt;
  }
  const std::optional<qint64> spooledTotal =
    nonDeferredSpooledCandidateCount(database, sessionId, errorMessage);
  if (!spooledTotal.has_value())
  {
    database.rollback();
    return std::nullopt;
  }
  const qint64 effectiveSpoolCap = std::max<qint64>(1, maximumSpooledDiscoveryFiles);
  const bool capacityReached = allowPrefetchBeyondActiveCapacity
    ? (*spooledTotal >= effectiveSpoolCap)
    : (capacity->total() >= kMaximumPendingDiscoveryFiles);
  if (capacityReached)
  {
    if (activeCandidateCapacityReached != nullptr)
    {
      *activeCandidateCapacityReached = true;
    }
    database.rollback();
    return std::nullopt;
  }

  // First choose a volume using the compact admission counters.  The old
  // query built a pending-by-volume GROUP BY over the entire file frontier
  // and then sorted every pending directory for each one-row lease.  Volume
  // selection is over the (usually tiny) seeded volume set; the second query
  // uses the `(session_id,volume_key,state,id)` frontier index for one FIFO
  // directory from that lane.
  //
  // The `LIMIT 1` inside both per-volume EXISTS probes is load-bearing: SQLite
  // 3.51 otherwise rewrites `WHERE ... EXISTS(correlated)` into a join that
  // enumerates the entire pending frontier of every volume and evaluates the
  // ORDER BY probe once per pending row, making each lease O(frontier).
  QSqlQuery volumeSelect(database);
  volumeSelect.prepare(QStringLiteral(
    "SELECT volume.volume_key "
    "FROM scan_discovery_volumes AS volume "
    "LEFT JOIN scan_discovery_active_volume_counts AS counts "
    "ON counts.session_id=volume.session_id AND counts.volume_key=volume.volume_key "
    "LEFT JOIN scan_discovery_spool_volume_counts AS spool_counts "
    "ON spool_counts.session_id=volume.session_id AND spool_counts.volume_key=volume.volume_key "
    "LEFT JOIN scan_discovery_volume_admission AS admission "
    "ON admission.session_id=volume.session_id AND admission.volume_key=volume.volume_key "
    "WHERE volume.session_id=? AND NOT EXISTS("
    "SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
    "WHERE deferred.session_id=volume.session_id AND deferred.volume_key=volume.volume_key "
    "AND deferred.is_deferred=1) AND EXISTS("
    "SELECT 1 FROM scan_discovery_dirs AS candidate "
    "WHERE candidate.session_id=volume.session_id AND candidate.volume_key=volume.volume_key AND ")
    + leasableDirectoryPredicate(QStringLiteral("candidate")) + QStringLiteral(" LIMIT 1) "
    "ORDER BY NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS ready "
    "WHERE ready.session_id=volume.session_id AND ready.volume_key=volume.volume_key "
    "AND ready.state=0 AND NOT EXISTS(SELECT 1 FROM scan_discovery_cloud_work AS cloud "
    "WHERE cloud.session_id=ready.session_id AND cloud.work_kind=1 AND cloud.work_id=ready.id) "
    "AND (ready.parent_directory_id IS NULL OR EXISTS(SELECT 1 FROM scan_discovery_dirs AS parent "
    "WHERE parent.id=ready.parent_directory_id AND (parent.state IN(2,3) "
    "OR (parent.cloud_backed=1 AND parent.state IN(0,1))))) LIMIT 1),"
    "CASE WHEN COALESCE(spool_counts.spooled_count,0) < ? THEN 0 ELSE 1 END,"
    "CASE WHEN (COALESCE(counts.pending_count,0)+COALESCE(counts.leased_count,0)) < ? "
    "THEN 0 ELSE 1 END,COALESCE(admission.directory_lease_count,0),"
    "COALESCE(spool_counts.spooled_count,0),"
    "(COALESCE(counts.pending_count,0)+COALESCE(counts.leased_count,0)),"
    "volume.volume_key LIMIT 1"));
  volumeSelect.bindValue(0, sessionId);
  volumeSelect.bindValue(1, nowMs());
  volumeSelect.bindValue(2, std::max<qint64>(1, volumeSoftSpooledFiles));
  volumeSelect.bindValue(3, kDiscoveryVolumeSoftLaneFiles);
  if (!volumeSelect.exec())
  {
    rollback(database, volumeSelect, errorMessage);
    return std::nullopt;
  }
  if (!volumeSelect.next())
  {
    database.rollback();
    return std::nullopt;
  }
  const QByteArray selectedVolumeKey = volumeSelect.value(0).toByteArray();
  volumeSelect.finish();

  QSqlQuery select(database);
  const QString directorySelectSql = QStringLiteral(
    "SELECT id,scope_ordinal,generation,relative_path,relative_path_key,volume_key,"
    "directory_file_id,retry_count,traversal_retry_count,cloud_backed FROM scan_discovery_dirs "
    "WHERE session_id=? AND volume_key=? AND ")
    + leasableDirectoryPredicate(QStringLiteral("scan_discovery_dirs"))
    + QStringLiteral(
    " AND %1 EXISTS(SELECT 1 FROM scan_discovery_cloud_work AS cloud "
    "WHERE cloud.session_id=scan_discovery_dirs.session_id AND cloud.work_kind=1 "
    "AND cloud.work_id=scan_discovery_dirs.id) ORDER BY id LIMIT 1");
  bool selected = false;
  for (int pass = 0; pass < 2; ++pass)
  {
    select.prepare(directorySelectSql.arg(pass == 0 ? QStringLiteral("NOT") : QString{}));
    select.bindValue(0, sessionId);
    select.bindValue(1, selectedVolumeKey);
    select.bindValue(2, nowMs());
    if (!select.exec())
    {
      rollback(database, select, errorMessage);
      return std::nullopt;
    }
    if (select.next())
    {
      selected = true;
      break;
    }
    if (select.lastError().isValid())
    {
      rollback(database, select, errorMessage);
      return std::nullopt;
    }
  }
  if (!selected)
  {
    // The volume eligibility probe and this keyset lookup are in the same
    // transaction, so an empty result indicates a malformed row or a
    // concurrent change.  Treat it as no lease and retry on the next take.
    database.rollback();
    return std::nullopt;
  }
  DiscoveryDirectory directory;
  directory.id = select.value(0).toLongLong();
  directory.sessionId = sessionId;
  directory.scopeOrdinal = select.value(1).toInt();
  directory.generation = select.value(2).toInt();
  directory.relativePath = select.value(3).toString();
  directory.relativePathKey = select.value(4).toByteArray();
  directory.volumeKey = select.value(5).toByteArray();
  directory.directoryFileId = select.value(6).toByteArray();
  directory.retryCount = select.value(7).toInt();
  directory.traversalRetryCount = select.value(8).toInt();
  directory.cloudBacked = select.value(9).toBool();
  directory.leaseToken = leaseToken;

  QSqlQuery update(database);
  update.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET state = 1, lease_token = ? "
    "WHERE id = ? AND session_id = ? AND state = 0"));
  update.bindValue(0, leaseToken);
  update.bindValue(1, directory.id);
  update.bindValue(2, sessionId);
  if (!update.exec() || update.numRowsAffected() != 1)
  {
    rollback(
      database,
      update.lastError().text().isEmpty() ? QStringLiteral("The directory lease was lost.")
                                          : update.lastError().text(),
      errorMessage);
    return std::nullopt;
  }
  QSqlQuery admission(database);
  admission.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volume_admission("
    "session_id,volume_key,directory_lease_count,file_lease_count,updated_ms) "
    "VALUES(?,?,1,0,?) ON CONFLICT(session_id,volume_key) DO UPDATE SET "
    "directory_lease_count=directory_lease_count+1,updated_ms=excluded.updated_ms"));
  admission.bindValue(0, sessionId);
  admission.bindValue(1, directory.volumeKey);
  admission.bindValue(2, nowMs());
  if (!admission.exec())
  {
    rollback(database, admission, errorMessage);
    return std::nullopt;
  }
  if (!database.commit())
  {
    rollback(database, database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  return directory;
}

std::optional<bool> DurableScanState::hasLeasableDirectory(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The leasable-directory probe request is invalid."), errorMessage);
    return std::nullopt;
  }
  bool resumable = false;
  if (!sessionIsResumable(database, sessionId, &resumable, errorMessage))
  {
    return std::nullopt;
  }
  if (!resumable)
  {
    return false;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume "
        "WHERE volume.session_id=? AND NOT EXISTS("
        "SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
        "WHERE deferred.session_id=volume.session_id AND deferred.volume_key=volume.volume_key "
        "AND deferred.is_deferred=1) AND EXISTS("
        "SELECT 1 FROM scan_discovery_dirs AS candidate "
        "WHERE candidate.session_id=volume.session_id "
        "AND candidate.volume_key=volume.volume_key AND ")
        + leasableDirectoryPredicate(QStringLiteral("candidate"))
        + QStringLiteral(" LIMIT 1))")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, nowMs());
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return query.value(0).toBool();
}

bool DurableScanState::appendDirectoryEnumerationChunk(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  const QVector<DiscoveryChildDirectory>& childDirectories,
  const QVector<DiscoveryFileCandidate>& fileCandidates,
  QString* errorMessage,
  qint64* insertedFileCount,
  qint64* insertedChildDirectoryCount,
  qint64* discoveredCandidateCountAfterCommit)
{
  QElapsedTimer totalTimer;
  totalTimer.start();
  QElapsedTimer phaseTimer;
  phaseTimer.start();
  qint64 beginTransactionNs = 0;
  qint64 layoutNs = 0;
  qint64 verifyLeaseNs = 0;
  qint64 childRowsNs = 0;
  qint64 fileRowsNs = 0;
  qint64 membershipNs = 0;
  qint64 commitNs = 0;
  if (insertedFileCount != nullptr)
  {
    *insertedFileCount = 0;
  }
  if (insertedChildDirectoryCount != nullptr)
  {
    *insertedChildDirectoryCount = 0;
  }
  if (discoveredCandidateCountAfterCommit != nullptr)
  {
    *discoveredCandidateCountAfterCommit = -1;
  }
  if (
    leasedDirectory.id <= 0 || leasedDirectory.sessionId <= 0
    || leasedDirectory.leaseToken.isEmpty()
    || childDirectories.size() + fileCandidates.size() > 4'096)
  {
    qCWarning(durableScanStateLog).noquote()
      << QStringLiteral(
           "{\"event\":\"discovery_envelope_rejected\",\"session_id\":%1,"
           "\"directory_id\":%2,\"lease_token_bytes\":%3,\"child_rows\":%4,\"candidate_rows\":%5}")
           .arg(leasedDirectory.sessionId)
           .arg(leasedDirectory.id)
           .arg(leasedDirectory.leaseToken.size())
           .arg(childDirectories.size())
           .arg(fileCandidates.size());
    return fail(QStringLiteral("The directory enumeration chunk is invalid."), errorMessage);
  }
  if (childDirectories.isEmpty() && fileCandidates.isEmpty())
  {
    return true;
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  beginTransactionNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();
  const bool compactDiscovery = compactDiscoveryScopeMetadataAvailable(
    database, leasedDirectory.sessionId, leasedDirectory.scopeOrdinal);
  layoutNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();
  QSqlQuery verify(database);
  verify.prepare(QStringLiteral(
    "SELECT 1 FROM scan_discovery_dirs "
    "WHERE id = ? AND session_id = ? AND state = 1 AND lease_token = ?"));
  verify.bindValue(0, leasedDirectory.id);
  verify.bindValue(1, leasedDirectory.sessionId);
  verify.bindValue(2, leasedDirectory.leaseToken);
  if (!verify.exec() || !verify.next())
  {
    rollback(
      database,
      verify.lastError().text().isEmpty() ? QStringLiteral("The directory lease was lost.")
                                          : verify.lastError().text(),
      errorMessage);
    return false;
  }
  verifyLeaseNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();

  qint64 insertedChildDirectories = 0;
  for (qsizetype offset = 0; offset < childDirectories.size();
       offset += kDiscoveryFileCommitBatchSize)
  {
    const qsizetype count = qMin<qsizetype>(
      kDiscoveryFileCommitBatchSize, childDirectories.size() - offset);
    if (!insertDiscoveryChildDirectoryRows(
          database,
          leasedDirectory,
          childDirectories,
          offset,
          count,
          &insertedChildDirectories,
          errorMessage))
    {
      database.rollback();
      return false;
    }
  }
  childRowsNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();

  const qint64 timestamp = nowMs();
  for (qsizetype offset = 0; offset < fileCandidates.size();
       offset += kDiscoveryFileCommitBatchSize)
  {
    const qsizetype count = qMin<qsizetype>(
      kDiscoveryFileCommitBatchSize, fileCandidates.size() - offset);
    if (!insertDiscoveryFileRows(
          database,
          leasedDirectory.sessionId,
          leasedDirectory.id,
          compactDiscovery,
          fileCandidates,
          offset,
          count,
          timestamp,
          errorMessage))
    {
      database.rollback();
      return false;
    }
  }
  fileRowsNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();
  qint64 insertedCandidates = 0;
  qint64 discoveredCandidateCount = -1;
  if (!registerDiscoveryCandidatesInTransaction(
        database, leasedDirectory.sessionId, fileCandidates, &insertedCandidates,
        &discoveredCandidateCount, errorMessage))
  {
    database.rollback();
    return false;
  }
  membershipNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();
  if (!database.commit())
  {
    rollback(database, database.lastError().text(), errorMessage);
    return false;
  }
  commitNs = phaseTimer.nsecsElapsed();
  if (insertedFileCount != nullptr)
  {
    *insertedFileCount = insertedCandidates;
  }
  if (insertedChildDirectoryCount != nullptr)
  {
    *insertedChildDirectoryCount = insertedChildDirectories;
  }
  if (discoveredCandidateCountAfterCommit != nullptr)
  {
    *discoveredCandidateCountAfterCommit = discoveredCandidateCount;
  }
  // Every envelope used to be logged here, which dominated the diagnostics
  // rotation budget during large discoveries. Only slow envelopes remain
  // interesting for diagnosing writer stalls.
  constexpr qint64 kSlowDiscoveryEnvelopeLogThresholdNs = 50'000'000;
  const qint64 totalEnvelopeNs = totalTimer.nsecsElapsed();
  if (totalEnvelopeNs < kSlowDiscoveryEnvelopeLogThresholdNs)
  {
    return true;
  }
  qCInfo(durableScanStateLog).noquote()
    << QStringLiteral(
         "{\"event\":\"discovery_envelope_sql\",\"session_id\":%1,"
         "\"directory_id\":%2,\"child_rows\":%3,\"candidate_rows\":%4,"
         "\"inserted_children\":%5,\"inserted_candidates\":%6,"
         "\"begin_transaction_ns\":%7,\"layout_ns\":%8,\"verify_lease_ns\":%9,"
         "\"child_rows_ns\":%10,\"file_rows_ns\":%11,\"membership_ns\":%12,"
         "\"commit_ns\":%13,\"total_ns\":%14}")
         .arg(leasedDirectory.sessionId)
         .arg(leasedDirectory.id)
         .arg(childDirectories.size())
         .arg(fileCandidates.size())
         .arg(insertedChildDirectories)
         .arg(insertedCandidates)
         .arg(beginTransactionNs)
         .arg(layoutNs)
         .arg(verifyLeaseNs)
         .arg(childRowsNs)
         .arg(fileRowsNs)
         .arg(membershipNs)
         .arg(commitNs)
         .arg(totalEnvelopeNs);
  return true;
}

bool DurableScanState::finishDirectoryEnumeration(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  QString* errorMessage)
{
  return finishDirectoryEnumeration(
    database, leasedDirectory, DirectoryEnumerationOutcome::Complete, errorMessage, nullptr);
}

bool DurableScanState::finishDirectoryEnumeration(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  const DirectoryEnumerationOutcome outcome,
  QString* errorMessage,
  DirectoryEnumerationFinishResult* result)
{
  switch (outcome)
  {
    case DirectoryEnumerationOutcome::Complete:
      return finishLeasedDirectoryEnumeration(
        database, leasedDirectory, QString{}, QString{}, false, errorMessage, result);
    case DirectoryEnumerationOutcome::InvalidEntries:
      return finishLeasedDirectoryEnumeration(
        database,
        leasedDirectory,
        QStringLiteral(
          "At least one child entry lacked a canonical path key or durable physical identity."),
        QStringLiteral(
          "One or more directory entries lacked stable path or physical identity metadata. "
          "Validated siblings were preserved; coverage remains partial."),
        false,
        errorMessage,
        result);
    case DirectoryEnumerationOutcome::TraversalFailed:
      return finishLeasedDirectoryEnumeration(
        database,
        leasedDirectory,
        QStringLiteral(
          "The native directory walk failed again after %1 automatic retries; validated "
          "entries discovered before the failure were preserved.")
          .arg(kMaximumDirectoryTraversalRetries),
        QStringLiteral(
          "A directory's native walk kept failing after automatic retries. Validated "
          "siblings were preserved; coverage remains partial."),
        true,
        errorMessage,
        result);
  }
  return fail(QStringLiteral("The directory enumeration outcome is invalid."), errorMessage);
}

bool isAuthoritativeMissingDirectoryFailure(const DirectoryIssueFailureDetails& details) noexcept
{
  return details.failureCode >= 0 && details.failureOperation >= 0
         && isAuthoritativeMissingComponent(
           static_cast<FileIdentityErrorCode>(details.failureCode),
           static_cast<FileIdentityOperation>(details.failureOperation),
           static_cast<NativeErrorDomain>(details.nativeErrorDomain),
           details.nativeError);
}

bool DurableScanState::retireIntrinsicProtectedDirectory(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  QString* errorMessage)
{
  if (
    leasedDirectory.id <= 0 || leasedDirectory.sessionId <= 0
    || leasedDirectory.leaseToken.isEmpty())
  {
    return fail(QStringLiteral("The protected directory lease is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  if (!retireLeasedDirectoryInTransaction(
        database,
        leasedDirectory,
        true,
        QStringLiteral("The protected directory lease was lost."),
        errorMessage))
  {
    database.rollback();
    return false;
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::retireVanishedDirectory(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  const DirectoryIssueFailureDetails& details,
  QString* errorMessage, DirectoryCompletionDrainResult* completionResult)
{
  if (completionResult != nullptr)
    *completionResult = {};
  if (
    leasedDirectory.id <= 0 || leasedDirectory.sessionId <= 0
    || leasedDirectory.leaseToken.isEmpty() || leasedDirectory.relativePathKey.isEmpty())
  {
    return fail(QStringLiteral("The vanished directory lease is invalid."), errorMessage);
  }
  if (!isAuthoritativeMissingDirectoryFailure(details))
  {
    return fail(
      QStringLiteral("Only an authoritative missing-component failure can retire a directory."),
      errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  // A folder that no longer exists is not an issue: drop any failure an
  // earlier take archived for this path, and drop the cached files that were
  // indexed beneath it so they never surface as duplicate candidates.
  if (!dropVanishedDirectoryStateInTransaction(
        database,
        leasedDirectory.sessionId,
        leasedDirectory.scopeOrdinal,
        leasedDirectory.relativePath,
        leasedDirectory.relativePathKey,
        errorMessage))
  {
    database.rollback();
    return false;
  }
  if (
    !retireLeasedDirectoryInTransaction(
      database,
      leasedDirectory,
      false,
      QStringLiteral("The vanished directory lease was lost."),
      errorMessage))
  {
    database.rollback();
    return false;
  }
  const auto completion = drainDirectoryCompletionQueueInTransaction(
    database, leasedDirectory.sessionId, kDirectoryCompletionBatchSize, errorMessage);
  if (!completion)
  {
    database.rollback();
    return false;
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  if (completionResult != nullptr)
    *completionResult = *completion;
  return true;
}

bool DurableScanState::requeueReplacedDirectory(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  const QByteArray& observedFileId,
  QString* errorMessage)
{
  if (
    leasedDirectory.id <= 0 || leasedDirectory.sessionId <= 0
    || leasedDirectory.leaseToken.isEmpty() || observedFileId.size() != 16)
  {
    return fail(QStringLiteral("The replaced directory lease is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  // A lease is replaced before enumeration, so it normally owns no child
  // work.  Retire any it does own: it belongs to the directory that is gone.
  QSqlQuery dependents(database);
  dependents.prepare(QStringLiteral(
    "SELECT EXISTS(SELECT 1 FROM scan_discovery_dirs WHERE parent_directory_id=?) "
    "OR EXISTS(SELECT 1 FROM scan_discovery_files WHERE directory_id=?) "
    "OR EXISTS(SELECT 1 FROM scan_discovery_file_spool WHERE session_id=? AND directory_id=?)"));
  dependents.bindValue(0, leasedDirectory.id);
  dependents.bindValue(1, leasedDirectory.id);
  dependents.bindValue(2, leasedDirectory.sessionId);
  dependents.bindValue(3, leasedDirectory.id);
  if (!dependents.exec() || !dependents.next())
  {
    return rollback(database, dependents, errorMessage);
  }
  const bool hasDependentRows = dependents.value(0).toBool();
  dependents.finish();
  if (hasDependentRows)
  {
    for (const QString& sql :
         {QStringLiteral("DELETE FROM scan_discovery_dirs WHERE parent_directory_id=? AND session_id=?"),
          QStringLiteral("DELETE FROM scan_discovery_files WHERE directory_id=? AND session_id=?"),
          QStringLiteral(
            "DELETE FROM scan_discovery_file_spool WHERE directory_id=? AND session_id=?")})
    {
      QSqlQuery retire(database);
      retire.prepare(sql);
      retire.bindValue(0, leasedDirectory.id);
      retire.bindValue(1, leasedDirectory.sessionId);
      if (!retire.exec())
      {
        return rollback(database, retire, errorMessage);
      }
    }
    if (!invalidateDiscoveryCandidatePlanInTransaction(
          database, leasedDirectory.sessionId, errorMessage))
    {
      database.rollback();
      return false;
    }
  }
  // The path now names a different physical directory, so earlier failed
  // walks of the old one do not count against the replacement's retries.
  QSqlQuery requeue(database);
  requeue.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET state=0, lease_token=NULL, directory_file_id=?, "
    "pending_file_jobs=0, error='', retry_count=retry_count+1, traversal_retry_count=0 "
    "WHERE id=? AND session_id=? AND state=1 AND lease_token=?"));
  requeue.bindValue(0, observedFileId);
  requeue.bindValue(1, leasedDirectory.id);
  requeue.bindValue(2, leasedDirectory.sessionId);
  requeue.bindValue(3, leasedDirectory.leaseToken);
  if (!requeue.exec() || requeue.numRowsAffected() != 1)
  {
    return rollback(
      database,
      requeue.lastError().text().isEmpty()
        ? QStringLiteral("The replaced directory lease was lost.")
        : requeue.lastError().text(),
      errorMessage);
  }
  if (!dropVanishedDirectoryStateInTransaction(
        database,
        leasedDirectory.sessionId,
        leasedDirectory.scopeOrdinal,
        leasedDirectory.relativePath,
        leasedDirectory.relativePathKey,
        errorMessage))
  {
    database.rollback();
    return false;
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::rejectLeasedDirectory(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  const QString& reason,
  QString* errorMessage)
{
  return rejectLeasedDirectory(
    database, leasedDirectory, reason, DirectoryIssueFailureDetails{}, errorMessage);
}

bool DurableScanState::rejectLeasedDirectory(
  QSqlDatabase& database,
  const DiscoveryDirectory& leasedDirectory,
  const QString& reason,
  const DirectoryIssueFailureDetails& details,
  QString* errorMessage, DirectoryCompletionDrainResult* completionResult)
{
  if (completionResult != nullptr)
    *completionResult = {};
  if (
    leasedDirectory.id <= 0 || leasedDirectory.sessionId <= 0
    || leasedDirectory.leaseToken.isEmpty() || reason.trimmed().isEmpty())
  {
    return fail(QStringLiteral("The rejected directory lease is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  QSqlQuery reject(database);
  reject.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET state = 3, lease_token = NULL, "
    "pending_file_jobs = 0, retry_count = retry_count + 1, error = ? "
    "WHERE id = ? AND session_id = ? AND state = 1 AND lease_token = ?"));
  reject.bindValue(0, reason.left(512));
  reject.bindValue(1, leasedDirectory.id);
  reject.bindValue(2, leasedDirectory.sessionId);
  reject.bindValue(3, leasedDirectory.leaseToken);
  if (!reject.exec() || reject.numRowsAffected() != 1)
  {
    return rollback(
      database,
      reject.lastError().text().isEmpty()
        ? QStringLiteral("The rejected directory lease was lost.")
        : reject.lastError().text(),
      errorMessage);
  }
  if (!upsertDirectoryIssue(
        database,
        leasedDirectory,
        classifyDirectoryIssueReason(reason),
        reason,
        errorMessage,
        &details))
  {
    database.rollback();
    return false;
  }
  if (
    !enqueueCompletedDirectoryParent(
      database, leasedDirectory.sessionId, leasedDirectory.id, errorMessage))
  {
    database.rollback();
    return false;
  }
  QSqlQuery session(database);
  session.prepare(QStringLiteral(
    "UPDATE scan_discovery_sessions SET state = 4, coverage_state = 0, "
    "completed_ms = NULL, updated_ms = ?, error = ? WHERE id = ?"));
  session.bindValue(0, nowMs());
  session.bindValue(
    1,
    QStringLiteral(
      "One or more directories could not be safely reopened. Coverage remains partial."));
  session.bindValue(2, leasedDirectory.sessionId);
  if (!session.exec() || session.numRowsAffected() != 1)
  {
    return rollback(database, session, errorMessage);
  }
  const auto completion = drainDirectoryCompletionQueueInTransaction(
    database, leasedDirectory.sessionId, kDirectoryCompletionBatchSize, errorMessage);
  if (!completion)
  {
    database.rollback();
    return false;
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  if (completionResult != nullptr)
    *completionResult = *completion;
  return true;
}

QVector<DiscoveryFileCandidate> DurableScanState::leaseFileCandidates(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int maximumCount,
  QString* errorMessage,
  const qint64 desiredActiveCount,
  const PreparedStageRunMarkerOwner* preparedStageRunOwner)
{
  QVector<DiscoveryFileCandidate> result;
  const int limit = std::clamp(maximumCount, 1, kDiscoveryFileCommitBatchSize);
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return result;
  }
  QElapsedTimer leaseTimer;
  leaseTimer.start();
  QElapsedTimer phaseTimer;
  phaseTimer.start();
  qint64 activeCandidateCountsNs = 0;
  qint64 promotionNs = 0;
  qint64 volumeQueryNs = 0;
  qint64 candidateIdQueryNs = 0;
  qint64 selectionNs = 0;
  qint64 hydrationNs = 0;
  qint64 admissionNs = 0;
  qint64 commitNs = 0;
  bool resumable = false;
  if (!sessionIsResumable(database, sessionId, &resumable, errorMessage))
  {
    database.rollback();
    return result;
  }
  if (!resumable)
  {
    database.rollback();
    return result;
  }
  const std::optional<DiscoveryActiveCandidateCounts> activeCandidates =
    rebindCloudWorkInTransaction(database, sessionId, errorMessage)
      ? activeCandidateCounts(database, sessionId, errorMessage) : std::nullopt;
  if (!activeCandidates.has_value())
  {
    database.rollback();
    return result;
  }
  activeCandidateCountsNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();
  const qint64 boundedDesiredActiveCount = desiredActiveCount > 0
                                             ? qBound<qint64>(
                                                 1,
                                                 desiredActiveCount,
                                                 kMaximumPendingDiscoveryFiles)
                                             : qint64{0};
  const bool belowPromotionTarget = boundedDesiredActiveCount > 0
                                      ? activeCandidates->total() < boundedDesiredActiveCount
                                      : activeCandidates->total()
                                          <= kDiscoverySpoolPromotionLowWatermarkFiles;
  if (belowPromotionTarget)
  {
    if (!promoteDeferredFileCandidates(database, sessionId, errorMessage))
    {
      return result;
    }
    if (!rebindCloudWorkInTransaction(database, sessionId, errorMessage))
    {
      database.rollback();
      return {};
    }
  }
  promotionNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();
  struct VolumeLeaseCandidates final
  {
    QByteArray volumeKey;
    qint64 fileLeaseCount = 0;
    // Keep only the bounded indexed frontier IDs until the global fair round
    // has selected the lease.  Hydrating every volume's page here used to
    // materialize up to volume_count * limit full metadata rows even though
    // only `limit` rows could ever be leased.
    QVector<qint64> candidateIds;
    QSet<qint64> cloudRetryIds;
  };
  QVector<VolumeLeaseCandidates> volumes;
  QSqlQuery volumeQuery(database);
  volumeQuery.prepare(QStringLiteral(
    "SELECT volume.volume_key,COALESCE(admission.file_lease_count,0) "
    "FROM scan_discovery_volumes AS volume "
    "LEFT JOIN scan_discovery_volume_admission AS admission "
    "ON admission.session_id=volume.session_id AND admission.volume_key=volume.volume_key "
    "WHERE volume.session_id=? AND NOT EXISTS("
    "SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
    "WHERE deferred.session_id=volume.session_id AND deferred.volume_key=volume.volume_key "
    "AND deferred.is_deferred=1) AND EXISTS("
    // activeCandidateCounts() has already initialized and validated the
    // trigger-maintained per-volume counters above.  Consult that bounded
    // counter instead of probing the complete pending-file index once per
    // volume on every lease.  The old correlated files+directories EXISTS
    // walked the entire pending frontier for a volume whose first pending
    // row happened to be late in the index, turning each 256-row lease into a
    // multi-million-row read.
    "SELECT 1 FROM scan_discovery_active_volume_counts AS counts "
    "WHERE counts.session_id=volume.session_id AND counts.volume_key=volume.volume_key "
    "AND counts.pending_count>0) "
    "ORDER BY COALESCE(admission.file_lease_count,0),volume.volume_key"));
  volumeQuery.bindValue(0, sessionId);
  if (!volumeQuery.exec())
  {
    rollback(database, volumeQuery, errorMessage);
    return {};
  }
  while (volumeQuery.next())
  {
    volumes.push_back(VolumeLeaseCandidates{
      .volumeKey = volumeQuery.value(0).toByteArray(),
      .fileLeaseCount = qMax<qint64>(0, volumeQuery.value(1).toLongLong()),
    });
  }
  if (volumeQuery.lastError().isValid())
  {
    rollback(database, volumeQuery, errorMessage);
    return {};
  }
  volumeQuery.finish();
  volumeQueryNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();

  qint64 queriedCandidateIds = 0;

  // Fetch only a bounded page of IDs independently for each volume.  The
  // previous query selected every metadata column for each volume's page even
  // though the fair merge can lease at most `limit` rows in total.  Starting
  // with the volume's indexed directory lane and seeking into the
  // `(directory_id,state,id)` file index means unrelated-volume files are
  // never walked.  There is no SQL ORDER BY here on purpose: ordering by
  // file.id would require a temporary sort after the directory-first seek.
  // The bounded in-memory merge below still provides deterministic volume
  // fairness, and the index provides deterministic directory/file traversal
  // within a lane.  The selected IDs are hydrated in one primary-key query
  // after fairness has been decided.
  for (VolumeLeaseCandidates& volume : volumes)
  {
    for (int cloudPass = 0; cloudPass < 2 && volume.candidateIds.size() < limit; ++cloudPass)
    {
    QSqlQuery query(database);
    query.prepare(QStringLiteral(
      "SELECT file.id "
      "FROM scan_discovery_dirs AS directory "
      "INDEXED BY idx_scan_discovery_dirs_volume_pending_files_active "
      "CROSS JOIN scan_discovery_files AS file INDEXED BY idx_scan_discovery_files_directory "
      "WHERE directory.session_id=? AND directory.volume_key=? "
      // A leased directory can have a durable file prefix while its native
      // walker is still suspended. Those rows are safe to validate now; the
      // directory lease continues to protect discovery ownership.
      "AND directory.state IN (0,1,2) AND directory.pending_file_jobs>0 "
      "AND file.session_id=directory.session_id AND file.directory_id=directory.id "
      "AND file.state=0 "
      "%1 "
      "AND NOT EXISTS(SELECT 1 FROM scan_discovery_volume_deferrals AS deferred "
      "WHERE deferred.session_id=file.session_id AND deferred.volume_key=directory.volume_key "
      "AND deferred.is_deferred=1) LIMIT ?")
        .arg(cloudPass == 0
          ? QStringLiteral("AND NOT EXISTS(SELECT 1 FROM scan_discovery_cloud_work AS cloud "
              "WHERE cloud.session_id=file.session_id AND cloud.work_kind=0 AND cloud.work_id=file.id)")
          : QStringLiteral("AND EXISTS(SELECT 1 FROM scan_discovery_cloud_work AS cloud "
              "WHERE cloud.session_id=file.session_id AND cloud.work_kind=0 AND cloud.work_id=file.id "
              "AND cloud.next_retry_ms<=?)")));
    query.bindValue(0, sessionId);
    query.bindValue(1, volume.volumeKey);
    if (cloudPass == 1)
      query.bindValue(2, nowMs());
    query.bindValue(cloudPass == 0 ? 2 : 3, limit - volume.candidateIds.size());
    if (!query.exec())
    {
      rollback(database, query, errorMessage);
      return {};
    }
    volume.candidateIds.reserve(limit);
    while (query.next())
    {
      const qint64 id = query.value(0).toLongLong();
      volume.candidateIds.push_back(id);
      if (cloudPass == 1)
        volume.cloudRetryIds.insert(id);
    }
    if (query.lastError().isValid())
    {
      rollback(database, query, errorMessage);
      return {};
    }
    }
    queriedCandidateIds += volume.candidateIds.size();
  }
  candidateIdQueryNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();

  QVector<qint64> ids;
  QHash<QByteArray, qint64> leasedByVolume;
  struct LeaseOrderItem final
  {
    qint64 fileLeaseCount = 0;
    int turn = 0;
    QByteArray volumeKey;
    qint64 id = 0;
    bool cloudRetry = false;
  };
  QVector<LeaseOrderItem> order;
  for (qsizetype volumeIndex = 0; volumeIndex < volumes.size(); ++volumeIndex)
  {
    const VolumeLeaseCandidates& volume = volumes.at(volumeIndex);
    for (qsizetype candidateIndex = 0; candidateIndex < volume.candidateIds.size(); ++candidateIndex)
    {
      order.push_back(LeaseOrderItem{
        .fileLeaseCount = volume.fileLeaseCount,
        .turn = static_cast<int>(candidateIndex),
        .volumeKey = volume.volumeKey,
        .id = volume.candidateIds.at(candidateIndex),
        .cloudRetry = volume.cloudRetryIds.contains(volume.candidateIds.at(candidateIndex)),
      });
    }
  }
  std::sort(order.begin(), order.end(), [](const LeaseOrderItem& left, const LeaseOrderItem& right) {
    if (left.cloudRetry != right.cloudRetry)
      return !left.cloudRetry;
    // Serve one candidate from each eligible volume before taking a second
    // from any volume. Cumulative admission history is only a tie-breaker
    // within a round: prioritizing it across rounds can fill every bounded
    // Head/Prepared lease with one drive for thousands of transactions after
    // a restart, despite another drive having pending candidates.
    if (left.turn != right.turn)
      return left.turn < right.turn;
    if (left.fileLeaseCount != right.fileLeaseCount)
      return left.fileLeaseCount < right.fileLeaseCount;
    if (left.volumeKey != right.volumeKey)
      return left.volumeKey < right.volumeKey;
    return left.id < right.id;
  });
  const qsizetype selectedCount = qMin<qsizetype>(limit, order.size());
  QVector<LeaseOrderItem> selectedOrder;
  selectedOrder.reserve(selectedCount);
  result.reserve(selectedCount);
  const auto currentCapacity = activeCandidateCounts(database, sessionId, errorMessage);
  if (!currentCapacity)
  {
    database.rollback();
    return {};
  }
  qint64 retryCapacity = qMax<qint64>(0, kMaximumPendingDiscoveryFiles - currentCapacity->total());
  for (qsizetype index = 0; index < selectedCount; ++index)
  {
    const LeaseOrderItem& item = order.at(index);
    if (item.cloudRetry && retryCapacity-- <= 0)
      continue;
    leasedByVolume[item.volumeKey] = leasedByVolume.value(item.volumeKey) + 1;
    ids.push_back(item.id);
    selectedOrder.push_back(item);
  }
  selectionNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();

  // Hydrate only the selected IDs. NOT INDEXED still permits INTEGER PRIMARY
  // KEY lookups and prevents a session/state index from adding an unnecessary
  // secondary-tree traversal (or scanning a larger lane as statistics change).
  // CROSS JOIN then fixes directory/scope lookups behind that bounded prefix.
  // Keep the metadata and compact-path checks from the old per-volume query.
  QHash<qint64, DiscoveryFileCandidate> hydrated;
  hydrated.reserve(ids.size());
  if (!ids.isEmpty())
  {
    QStringList placeholders;
    placeholders.reserve(ids.size());
    for (qsizetype index = 0; index < ids.size(); ++index)
    {
      placeholders.push_back(QStringLiteral("?"));
    }
    QSqlQuery query(database);
    query.prepare(QStringLiteral(
      "SELECT file.id,file.directory_id,file.relative_path,file.path_key,"
      "file.leaf_name,file.leaf_key,file.volume_serial,file.file_id,file.parent_volume_serial,"
      "file.parent_file_id,file.media_type,file.size_bytes,file.file_created_ms,"
      "file.file_modified_ms,file.file_accessed_ms,file.attributes,directory.scope_ordinal,"
      "directory.volume_key,directory.relative_path,scope.locator,directory.cloud_backed,file.reparse_tag "
      "FROM scan_discovery_files AS file NOT INDEXED "
      "CROSS JOIN scan_discovery_dirs AS directory "
      "LEFT JOIN scan_discovery_scopes AS scope "
      "ON scope.session_id=file.session_id AND scope.scope_kind=0 "
      "AND scope.ordinal=directory.scope_ordinal "
      "WHERE file.session_id=? AND file.state=0 AND directory.session_id=file.session_id "
      "AND directory.id=file.directory_id AND file.id IN (%1)")
        .arg(placeholders.join(QLatin1Char(','))));
    query.bindValue(0, sessionId);
    for (qsizetype index = 0; index < ids.size(); ++index)
    {
      query.bindValue(static_cast<int>(index + 1), ids.at(index));
    }
    if (!query.exec())
    {
      rollback(database, query, errorMessage);
      return {};
    }
    while (query.next())
    {
      DiscoveryFileCandidate candidate;
      candidate.id = query.value(0).toLongLong();
      candidate.sessionId = sessionId;
      candidate.directoryId = query.value(1).toLongLong();
      candidate.relativePath = query.value(2).toString();
      candidate.pathKey = query.value(3).toByteArray();
      const QString leafName = query.value(4).toString();
      const QByteArray leafKey = query.value(5).toByteArray();
      if (!leafName.isEmpty() || !leafKey.isEmpty())
      {
        if (!materializeCompactDiscoveryPath(
              query.value(18).toString(),
              query.value(19).toString(),
              leafName,
              leafKey,
              &candidate.relativePath,
              &candidate.pathKey))
        {
          rollback(
            database,
            QStringLiteral("A compact discovery row has an invalid leaf or scope identity "
                           "(directory='%1', scope='%2', leaf='%3', leaf_key_bytes=%4).")
              .arg(query.value(18).toString())
              .arg(query.value(19).toString())
              .arg(leafName)
              .arg(leafKey.size()),
            errorMessage);
          return {};
        }
      }
      candidate.volumeSerial = query.value(6).toByteArray();
      candidate.fileId = query.value(7).toByteArray();
      candidate.parentVolumeSerial = query.value(8).toByteArray();
      candidate.parentFileId = query.value(9).toByteArray();
      candidate.mediaType = static_cast<MediaType>(query.value(10).toInt());
      candidate.sizeBytes = query.value(11).toLongLong();
      candidate.createdMs = query.value(12).toLongLong();
      candidate.modifiedMs = query.value(13).toLongLong();
      candidate.accessedMs = query.value(14).toLongLong();
      candidate.attributes = query.value(15).toUInt();
      candidate.scopeOrdinal = query.value(16).toInt();
      candidate.volumeKey = query.value(17).toByteArray();
      candidate.cloudBacked = query.value(20).toBool();
      candidate.reparseTag = query.value(21).toUInt();
      hydrated.insert(candidate.id, std::move(candidate));
    }
    if (query.lastError().isValid())
    {
      rollback(database, query, errorMessage);
      return {};
    }
  }
  if (hydrated.size() != ids.size())
  {
    rollback(
      database,
      QStringLiteral("The selected discovery candidates changed before hydration."),
      errorMessage);
    return {};
  }
  for (const LeaseOrderItem& item : std::as_const(selectedOrder))
  {
    auto hydratedCandidate = hydrated.find(item.id);
    if (hydratedCandidate == hydrated.end())
    {
      rollback(
        database,
        QStringLiteral("A selected discovery candidate was not hydrated."),
        errorMessage);
      return {};
    }
    result.push_back(std::move(hydratedCandidate.value()));
  }
  QVector<QByteArray> leasedPathKeys;
  leasedPathKeys.reserve(result.size());
  for (const DiscoveryFileCandidate& candidate : std::as_const(result))
  {
    leasedPathKeys.push_back(candidate.pathKey);
  }
  const auto membershipHints = loadCheckedGenerationLeaseHints(
    database, sessionId, std::nullopt, leasedPathKeys, errorMessage);
  if (!membershipHints.has_value())
  {
    database.rollback();
    return {};
  }
  for (DiscoveryFileCandidate& candidate : result)
  {
    const auto hint = membershipHints->constFind(candidate.pathKey);
    if (hint == membershipHints->constEnd())
    {
      continue;
    }
    candidate.checkedGenerationAtLease = hint->checkedGeneration;
    candidate.checkedGenerationAtLeaseKnown = hint->known;
    candidate.membershipPresentAtLease = true;
  }
  const qint64 hydratedRows = hydrated.size();
  hydrationNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();
  if (!bindIdsAndExecute(
        database,
        QStringLiteral(
          "UPDATE scan_discovery_files SET state = 1, updated_ms = ? "
          "WHERE session_id = ? AND state = 0 AND id IN (%1)"),
        sessionId,
        ids,
        {nowMs()},
        errorMessage))
  {
    database.rollback();
    return {};
  }
  QList<QByteArray> leasedVolumeKeys = leasedByVolume.keys();
  std::sort(leasedVolumeKeys.begin(), leasedVolumeKeys.end());
  QSqlQuery admission(database);
  admission.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volume_admission("
    "session_id,volume_key,directory_lease_count,file_lease_count,updated_ms) "
    "VALUES(?,?,0,?,?) ON CONFLICT(session_id,volume_key) DO UPDATE SET "
    "file_lease_count=file_lease_count+excluded.file_lease_count,"
    "updated_ms=excluded.updated_ms"));
  const qint64 admissionTimestamp = nowMs();
  for (const QByteArray& volumeKey : std::as_const(leasedVolumeKeys))
  {
    admission.bindValue(0, sessionId);
    admission.bindValue(1, volumeKey);
    admission.bindValue(2, leasedByVolume.value(volumeKey));
    admission.bindValue(3, admissionTimestamp);
    if (!admission.exec())
    {
      rollback(database, admission, errorMessage);
      return {};
    }
  }
  if (preparedStageRunOwner != nullptr && !ids.isEmpty()
      && !markPreparedStageRunInTransaction(
           database, *preparedStageRunOwner, ids, sessionId, errorMessage))
  {
    database.rollback();
    return {};
  }
  admissionNs = phaseTimer.nsecsElapsed();
  phaseTimer.restart();
  if (!database.commit())
  {
    rollback(database, database.lastError().text(), errorMessage);
    return {};
  }
  commitNs = phaseTimer.nsecsElapsed();
  qCInfo(durableScanStateLog).noquote()
    << QStringLiteral(
         "{\"event\":\"candidate_lease_materialization\",\"session_id\":%1,"
         "\"requested_limit\":%2,\"volume_count\":%3,"
         "\"queried_candidate_ids\":%4,\"selected_candidate_ids\":%5,"
         "\"hydrated_rows\":%6,\"active_counts_ns\":%7,"
         "\"promotion_ns\":%8,\"volume_query_ns\":%9,"
         "\"id_query_ns\":%10,\"selection_ns\":%11,"
         "\"hydration_ns\":%12,\"admission_ns\":%13,"
         "\"commit_ns\":%14,\"total_ns\":%15}")
         .arg(sessionId)
         .arg(limit)
         .arg(volumes.size())
         .arg(queriedCandidateIds)
         .arg(ids.size())
         .arg(hydratedRows)
         .arg(activeCandidateCountsNs)
         .arg(promotionNs)
         .arg(volumeQueryNs)
         .arg(candidateIdQueryNs)
         .arg(selectionNs)
         .arg(hydrationNs)
         .arg(admissionNs)
         .arg(commitNs)
         .arg(leaseTimer.nsecsElapsed());
  return result;
}

bool DurableScanState::finishFileCandidates(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<qint64>& acceptedIds,
  const QVector<qint64>& rejectedIds,
  const QString& rejectionReason,
  QString* errorMessage,
  const bool manageTransaction,
  DirectoryCompletionDrainResult* completionResult,
  CandidateMembershipCheckDelta* membershipCheck)
{
  if (completionResult != nullptr)
  {
    *completionResult = {};
  }
  if (membershipCheck != nullptr)
  {
    *membershipCheck = {};
  }
  const QSet<qint64> accepted(acceptedIds.begin(), acceptedIds.end());
  const QSet<qint64> rejected(rejectedIds.begin(), rejectedIds.end());
  if (
    accepted.size() != acceptedIds.size() || rejected.size() != rejectedIds.size()
    || std::any_of(
      acceptedIds.cbegin(), acceptedIds.cend(), [](const qint64 id) { return id <= 0; })
    || std::any_of(
      rejectedIds.cbegin(), rejectedIds.cend(), [](const qint64 id) { return id <= 0; }))
  {
    return fail(
      QStringLiteral("The completed file batch contains duplicate or invalid identifiers."),
      errorMessage);
  }
  for (const qint64 id : accepted)
  {
    if (rejected.contains(id))
    {
      return fail(QStringLiteral("A file cannot be both accepted and rejected."), errorMessage);
    }
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }

  const auto failCompletion = [&](const QString& message) {
    if (completionResult != nullptr)
    {
      *completionResult = {};
    }
    if (membershipCheck != nullptr)
    {
      *membershipCheck = {};
    }
    database.rollback();
    return fail(message, errorMessage);
  };

  QElapsedTimer statementTimer;
  statementTimer.start();
  qint64 scratchNs = 0;
  qint64 stageIdsNs = 0;
  qint64 validateJobsNs = 0;
  qint64 collectAffectedNs = 0;
  qint64 validateCountersNs = 0;
  qint64 updateFilesNs = 0;
  qint64 updateDirectoriesNs = 0;
  qint64 enqueueCompletionNs = 0;
  qint64 drainCompletionNs = 0;
  qint64 membershipCheckNs = 0;
  qint64 updatedFileRows = 0;
  qint64 updatedDirectoryRows = 0;
  qint64 enqueuedCompletionRows = 0;
  qint64 processedQueueRows = 0;
  qint64 completedDirectories = 0;
  qint64 touchSessionNs = 0;
  qint64 commitNs = 0;
  CandidateMembershipCheckDelta localMembershipCheck;

  QSqlQuery scratch(database);
  const QStringList scratchStatements{
    QStringLiteral(
      "CREATE TEMP TABLE IF NOT EXISTS dedup_completed_file_jobs("
      "id INTEGER PRIMARY KEY,final_state INTEGER NOT NULL CHECK(final_state IN(2,3))) "
      "WITHOUT ROWID"),
    QStringLiteral(
      "CREATE TEMP TABLE IF NOT EXISTS dedup_affected_file_directories("
      "directory_id INTEGER PRIMARY KEY,completed_count INTEGER NOT NULL "
      "CHECK(completed_count>0)) WITHOUT ROWID"),
    QStringLiteral("DELETE FROM temp.dedup_completed_file_jobs"),
    QStringLiteral("DELETE FROM temp.dedup_affected_file_directories"),
  };
  for (const QString& statement : scratchStatements)
  {
    if (!scratch.exec(statement))
    {
      return failCompletion(scratch.lastError().text());
    }
  }
  scratchNs = statementTimer.nsecsElapsed();
  statementTimer.restart();

  const auto stageIds = [&](const QVector<qint64>& ids, const int finalState) {
    for (qsizetype offset = 0; offset < ids.size(); offset += kDiscoveryFileCommitBatchSize)
    {
      const qsizetype count =
        qMin<qsizetype>(kDiscoveryFileCommitBatchSize, ids.size() - offset);
      QStringList values;
      values.reserve(count);
      for (qsizetype index = 0; index < count; ++index)
      {
        values.push_back(QStringLiteral("(?,?)"));
      }
      QSqlQuery insert(database);
      if (!insert.prepare(
            QStringLiteral("INSERT INTO temp.dedup_completed_file_jobs(id,final_state) VALUES%1")
              .arg(values.join(QLatin1Char(',')))))
      {
        return fail(insert, errorMessage);
      }
      int bindIndex = 0;
      for (qsizetype index = 0; index < count; ++index)
      {
        insert.bindValue(bindIndex++, ids.at(offset + index));
        insert.bindValue(bindIndex++, finalState);
      }
      if (!insert.exec())
      {
        return fail(insert, errorMessage);
      }
    }
    return true;
  };
  if (!stageIds(acceptedIds, 2) || !stageIds(rejectedIds, 3))
  {
    if (completionResult != nullptr)
    {
      *completionResult = {};
    }
    if (membershipCheck != nullptr)
    {
      *membershipCheck = {};
    }
    database.rollback();
    return false;
  }
  stageIdsNs = statementTimer.nsecsElapsed();
  statementTimer.restart();

  const qint64 requestedCount = acceptedIds.size() + rejectedIds.size();
  QSqlQuery exact(database);
  exact.prepare(QStringLiteral(
    // Keep the bounded completion page as the outer loop. Without the
    // explicit CROSS JOIN SQLite may choose a large frontier index first,
    // probing every pending file/directory before consulting this page.
    "SELECT COUNT(*) FROM temp.dedup_completed_file_jobs AS completed "
    "CROSS JOIN scan_discovery_files AS file "
    "CROSS JOIN scan_discovery_dirs AS directory "
    "WHERE file.id=completed.id AND file.session_id=? AND file.state=1 "
    "AND directory.id=file.directory_id AND directory.session_id=file.session_id "
    // A yielded directory may still own its native enumeration lease while
    // the already-published file prefix is validated.  Its directory counter
    // is maintained by the same atomic completion transaction below; do not
    // reject those safe state=1 file leases as stale. A cloud timeout returns
    // only the directory lease to Pending; its committed prefix remains safe.
    "AND (directory.state IN (1,2) OR (directory.state=0 AND directory.cloud_backed=1))"));
  exact.bindValue(0, sessionId);
  if (!exact.exec() || !exact.next())
  {
    return failCompletion(exact.lastError().text());
  }
  if (exact.value(0).toLongLong() != requestedCount)
  {
    return failCompletion(
      QStringLiteral("A completed file job was stale, outside its session, or lost its directory."));
  }
  validateJobsNs = statementTimer.nsecsElapsed();
  statementTimer.restart();

  QSqlQuery affected(database);
  affected.prepare(QStringLiteral(
    "INSERT INTO temp.dedup_affected_file_directories(directory_id,completed_count) "
    "SELECT file.directory_id,COUNT(*) "
    "FROM temp.dedup_completed_file_jobs AS completed "
    "CROSS JOIN scan_discovery_files AS file "
    "WHERE file.id=completed.id AND file.session_id=? AND file.state=1 "
    "GROUP BY file.directory_id"));
  affected.bindValue(0, sessionId);
  if (!affected.exec())
  {
    return failCompletion(affected.lastError().text());
  }
  collectAffectedNs = statementTimer.nsecsElapsed();
  const qint64 affectedDirectoryCount = qMax<qint64>(0, affected.numRowsAffected());
  statementTimer.restart();

  QSqlQuery inconsistent(database);
  inconsistent.prepare(QStringLiteral(
    // pending_file_jobs is maintained in the same transactions that publish,
    // promote, lease, finish, and retire durable candidates.  Do not recount
    // every active/spooled row on each small completion batch: a directory
    // containing hundreds of thousands of candidates would make every commit
    // proportional to the entire directory.  Validate the bounded delta and
    // use existence probes only to protect the zero/non-zero transition.  An
    // exceptional mismatch still takes the existing explicit repair path,
    // where an exact recount is appropriate.
    "SELECT directory.id FROM temp.dedup_affected_file_directories AS affected "
    "CROSS JOIN scan_discovery_dirs AS directory "
    "WHERE directory.id=affected.directory_id AND directory.session_id=? "
    "AND (directory.pending_file_jobs<affected.completed_count OR ("
    "directory.pending_file_jobs=affected.completed_count AND ("
    "EXISTS(SELECT 1 FROM scan_discovery_files AS file "
    "WHERE file.directory_id=directory.id AND file.state IN(0,1) "
    "AND NOT EXISTS(SELECT 1 FROM temp.dedup_completed_file_jobs AS completed "
    "WHERE completed.id=file.id) LIMIT 1) OR "
    "(directory.state=2 AND EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
    "WHERE spool.session_id=directory.session_id AND spool.directory_id=directory.id LIMIT 1)))) OR ("
    "directory.pending_file_jobs>affected.completed_count AND "
    "NOT EXISTS(SELECT 1 FROM scan_discovery_files AS file "
    "WHERE file.directory_id=directory.id AND file.state IN(0,1) "
    "AND NOT EXISTS(SELECT 1 FROM temp.dedup_completed_file_jobs AS completed "
    "WHERE completed.id=file.id) LIMIT 1) AND "
    "(directory.state IN(0,1) OR NOT EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
    "WHERE spool.session_id=directory.session_id AND spool.directory_id=directory.id LIMIT 1)))) LIMIT 1"));
  inconsistent.bindValue(0, sessionId);
  if (!inconsistent.exec())
  {
    return failCompletion(inconsistent.lastError().text());
  }
  if (inconsistent.next())
  {
    return failCompletion(QStringLiteral(
      "A durable directory pending-file counter is inconsistent. "
      "Run bounded directory completion repair before resuming."));
  }
  validateCountersNs = statementTimer.nsecsElapsed();
  statementTimer.restart();

  const qint64 timestamp = nowMs();
  QSqlQuery updateFiles(database);
  updateFiles.prepare(QStringLiteral(
    "UPDATE scan_discovery_files SET "
    "state=(SELECT completed.final_state FROM temp.dedup_completed_file_jobs AS completed "
    "WHERE completed.id=scan_discovery_files.id),"
    "error=CASE WHEN (SELECT completed.final_state "
    "FROM temp.dedup_completed_file_jobs AS completed "
    "WHERE completed.id=scan_discovery_files.id)=3 THEN ? ELSE '' END,updated_ms=? "
    "WHERE session_id=? AND state=1 AND id IN("
    "SELECT id FROM temp.dedup_completed_file_jobs)"));
  updateFiles.bindValue(0, rejectionReason);
  updateFiles.bindValue(1, timestamp);
  updateFiles.bindValue(2, sessionId);
  if (!updateFiles.exec() || updateFiles.numRowsAffected() != requestedCount)
  {
    return failCompletion(
      updateFiles.lastError().text().isEmpty()
        ? QStringLiteral("The completed file batch changed before publication.")
        : updateFiles.lastError().text());
  }
  updatedFileRows = qMax<qint64>(0, updateFiles.numRowsAffected());
  updateFilesNs = statementTimer.nsecsElapsed();
  statementTimer.restart();

  // A completed frontier row is a unique membership validation boundary only
  // when it is represented by the current discovery plan.  Keep this lookup
  // bounded by the already-staged completion page; do not derive the count
  // from the prunable file frontier or scan the entire membership ledger.
  if (requestedCount > 0)
  {
    QSqlQuery identityQuery(database);
    if (!identityQuery.prepare(QStringLiteral(
          "SELECT generation,authorization_epoch,configuration_digest,"
          "unique_checked_count_valid "
          "FROM scan_discovery_sessions WHERE id=? AND state NOT IN (5,6)")))
    {
      return failCompletion(identityQuery.lastError().text());
    }
    identityQuery.bindValue(0, sessionId);
    if (!identityQuery.exec() || !identityQuery.next())
    {
      return failCompletion(
        identityQuery.lastError().text().isEmpty()
          ? QStringLiteral("The completed file session was not found.")
          : identityQuery.lastError().text());
    }
    DiscoveryCandidatePlanIdentity identity;
    identity.generation = identityQuery.value(0).toInt();
    identity.authorizationEpoch = identityQuery.value(1).toULongLong();
    identity.configurationDigest = identityQuery.value(2).toByteArray();
    const bool uniqueCountKnown = identityQuery.value(3).toBool();
    identityQuery.finish();

    QSqlQuery paths(database);
    if (!paths.prepare(QStringLiteral(
          // Fresh compact discovery rows intentionally leave file.path_key
          // NULL.  Materialize those rows from the already-bounded completion
          // page and their authorized directory/scope identity before asking
          // the membership marker to validate ownership.  Do not silently
          // drop them from the unique-checked receipt.
          "SELECT file.path_key,file.leaf_name,file.leaf_key,"
          "directory.relative_path,scope.locator "
          "FROM temp.dedup_completed_file_jobs AS completed "
          "CROSS JOIN scan_discovery_files AS file "
          "ON file.id=completed.id AND file.session_id=? "
          "CROSS JOIN scan_discovery_dirs AS directory "
          "ON directory.id=file.directory_id AND directory.session_id=file.session_id "
          "LEFT JOIN scan_discovery_scopes AS scope "
          "ON scope.session_id=directory.session_id AND scope.scope_kind=0 "
          "AND scope.ordinal=directory.scope_ordinal")))
    {
      return failCompletion(paths.lastError().text());
    }
    paths.bindValue(0, sessionId);
    if (!paths.exec())
    {
      return failCompletion(paths.lastError().text());
    }
    QSet<QByteArray> resolvedPathKeys;
    resolvedPathKeys.reserve(requestedCount);
    qint64 resolvedRows = 0;
    while (paths.next())
    {
      ++resolvedRows;
      QByteArray pathKey = paths.value(0).toByteArray();
      if (pathKey.isEmpty())
      {
        const QString leafName = paths.value(1).toString();
        const QByteArray leafKey = paths.value(2).toByteArray();
        if (!materializeCompactDiscoveryPath(
              paths.value(3).toString(),
              paths.value(4).toString(),
              leafName,
              leafKey,
              nullptr,
              &pathKey))
        {
          return failCompletion(
            QStringLiteral("A completed compact discovery row has no valid canonical path."));
        }
      }
      if (pathKey.isEmpty())
      {
        return failCompletion(
          QStringLiteral("A completed discovery row has no canonical path identity."));
      }
      resolvedPathKeys.insert(std::move(pathKey));
    }
    if (paths.lastError().isValid())
    {
      return failCompletion(paths.lastError().text());
    }
    if (resolvedRows != requestedCount)
    {
      return failCompletion(
        QStringLiteral("A completed file job was lost before its canonical path was resolved."));
    }
    // A session whose membership count is not known has no unique-total
    // proof; do not invent one.  A session with a known membership total, on the
    // other hand, must account for every bounded completion key before it can
    // publish a successful receipt.
    if (resolvedPathKeys.size() > kMaximumCandidateMembershipCheckKeys)
    {
      return failCompletion(QStringLiteral("The membership-check request is invalid."));
    }
    qint64 ownedCount = 0;
    QVector<MembershipGcKey> uncheckedKeys;
    if (!resolvedPathKeys.isEmpty())
    {
      MembershipPrefixCache prefixCache;
      QVector<MembershipGcKey> resolvedKeys;
      resolvedKeys.reserve(resolvedPathKeys.size());
      for (const QByteArray& pathKey : std::as_const(resolvedPathKeys))
      {
        const CompactMembershipKeyParts parts =
          DurableScanState::compactMembershipKeyParts(pathKey);
        QString lookupError;
        const std::optional<qint64> prefixId = lookupMembershipPrefixId(
          database, sessionId, parts.dirKey, prefixCache, &lookupError);
        if (!prefixId.has_value())
        {
          return failCompletion(
            lookupError.isEmpty() ? QStringLiteral("Membership prefix lookup failed.")
                                  : lookupError);
        }
        if (*prefixId <= 0)
        {
          if (uniqueCountKnown)
          {
            return failCompletion(
              QStringLiteral("A completed file job is missing current membership ownership."));
          }
          continue;
        }
        resolvedKeys.push_back(MembershipGcKey{*prefixId, parts.leafHash});
      }

      if (!resolvedKeys.isEmpty())
      {
        QSqlQuery membershipScratch(database);
        if (!membershipScratch.exec(QStringLiteral(
              "CREATE TEMP TABLE IF NOT EXISTS dedup_completed_file_path_keys("
              "prefix_id INTEGER NOT NULL,"
              "leaf_hash BLOB NOT NULL CHECK(length(leaf_hash)=16),"
              "PRIMARY KEY(prefix_id,leaf_hash)) WITHOUT ROWID"))
            || !membershipScratch.exec(
              QStringLiteral("DELETE FROM temp.dedup_completed_file_path_keys")))
        {
          return failCompletion(membershipScratch.lastError().text());
        }
        for (qsizetype offset = 0; offset < resolvedKeys.size();
             offset += kDiscoveryFileCommitBatchSize)
        {
          const qsizetype count = (std::min<qsizetype>)(
            kDiscoveryFileCommitBatchSize, resolvedKeys.size() - offset);
          QStringList values;
          values.reserve(count);
          for (qsizetype index = 0; index < count; ++index)
          {
            values.push_back(QStringLiteral("(?,?)"));
          }
          QSqlQuery insertKeys(database);
          if (!insertKeys.prepare(
                QStringLiteral(
                  "INSERT OR IGNORE INTO temp.dedup_completed_file_path_keys("
                  "prefix_id,leaf_hash) VALUES")
                + values.join(QLatin1Char(','))))
          {
            return failCompletion(insertKeys.lastError().text());
          }
          int bindIndex = 0;
          for (qsizetype index = 0; index < count; ++index)
          {
            const MembershipGcKey& entry = resolvedKeys.at(offset + index);
            insertKeys.bindValue(bindIndex++, entry.prefixId);
            insertKeys.bindValue(bindIndex++, entry.leafHash);
          }
          if (!insertKeys.exec())
          {
            return failCompletion(insertKeys.lastError().text());
          }
        }

        // Single pass over the PK-ordered temp set proves current-generation
        // ownership and emits unchecked keys already sorted by (prefix_id, leaf_hash).
        QSqlQuery ownedKeysQuery(database);
        if (!ownedKeysQuery.prepare(QStringLiteral(
              "SELECT requested.prefix_id, requested.leaf_hash, membership.checked_generation "
              "FROM temp.dedup_completed_file_path_keys AS requested "
              "CROSS JOIN scan_discovery_candidate_membership AS membership "
              "ON membership.session_id=? AND membership.prefix_id=requested.prefix_id "
              "AND membership.leaf_hash=requested.leaf_hash AND membership.plan_generation=? "
              "ORDER BY requested.prefix_id, requested.leaf_hash")))
        {
          return failCompletion(ownedKeysQuery.lastError().text());
        }
        ownedKeysQuery.bindValue(0, sessionId);
        ownedKeysQuery.bindValue(1, identity.generation);
        if (!ownedKeysQuery.exec())
        {
          return failCompletion(ownedKeysQuery.lastError().text());
        }
        uncheckedKeys.reserve(resolvedKeys.size());
        while (ownedKeysQuery.next())
        {
          ++ownedCount;
          if (ownedKeysQuery.value(2).toInt() != identity.generation)
          {
            uncheckedKeys.push_back(MembershipGcKey{
              ownedKeysQuery.value(0).toLongLong(), ownedKeysQuery.value(1).toByteArray()});
          }
        }
        if (ownedKeysQuery.lastError().isValid())
        {
          return failCompletion(ownedKeysQuery.lastError().text());
        }
      }
      if (uniqueCountKnown && ownedCount != resolvedPathKeys.size())
      {
        return failCompletion(
          QStringLiteral("A completed file job is missing current membership ownership."));
      }
    }
    if (ownedCount > 0
        && !markOwnedCandidateMembershipsCheckedInTransaction(
          database,
          sessionId,
          identity,
          uncheckedKeys,
          &localMembershipCheck.newlyChecked,
          errorMessage))
    {
      return failCompletion(
        errorMessage != nullptr && !errorMessage->isEmpty()
          ? *errorMessage
          : QStringLiteral("The completed file membership could not be marked."));
    }
    if (!readUniqueCheckedReceipt(
          database, sessionId, identity.generation, &localMembershipCheck, errorMessage))
    {
      return failCompletion(
        errorMessage != nullptr && !errorMessage->isEmpty()
          ? *errorMessage
        : QStringLiteral("The completed file membership receipt could not be read."));
    }
  }
  membershipCheckNs = statementTimer.nsecsElapsed();
  statementTimer.restart();

  QSqlQuery updateDirectories(database);
  updateDirectories.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET pending_file_jobs=pending_file_jobs-("
    "SELECT affected.completed_count FROM temp.dedup_affected_file_directories AS affected "
    "WHERE affected.directory_id=scan_discovery_dirs.id) "
    "WHERE session_id=? AND (state IN (1,2) OR (state=0 AND cloud_backed=1)) AND id IN("
    "SELECT directory_id FROM temp.dedup_affected_file_directories)"));
  updateDirectories.bindValue(0, sessionId);
  if (!updateDirectories.exec())
  {
    return failCompletion(updateDirectories.lastError().text());
  }
  if (updateDirectories.numRowsAffected() != affectedDirectoryCount)
  {
    return failCompletion(QStringLiteral(
      "An affected directory changed before its pending-file delta was applied."));
  }
  updatedDirectoryRows = qMax<qint64>(0, updateDirectories.numRowsAffected());
  updateDirectoriesNs = statementTimer.nsecsElapsed();
  statementTimer.restart();

  QSqlQuery enqueue(database);
  enqueue.prepare(QStringLiteral(
    "INSERT OR IGNORE INTO scan_directory_completion_queue("
    "session_id,directory_id,queued_ms) "
    // The affected-directory temp table is the bounded driver here as well;
    // do not let the ready-directory index be scanned globally after every
    // small candidate completion batch.
    "SELECT directory.session_id,directory.id,? "
    "FROM temp.dedup_affected_file_directories AS affected "
    "CROSS JOIN scan_discovery_dirs AS directory "
    "WHERE directory.id=affected.directory_id AND directory.session_id=? "
    "AND directory.state=2 "
    "AND directory.pending_file_jobs=0"));
  enqueue.bindValue(0, timestamp);
  enqueue.bindValue(1, sessionId);
  if (!enqueue.exec())
  {
    return failCompletion(enqueue.lastError().text());
  }
  enqueuedCompletionRows = qMax<qint64>(0, enqueue.numRowsAffected());
  enqueueCompletionNs = statementTimer.nsecsElapsed();
  statementTimer.restart();
  const std::optional<DirectoryCompletionDrainResult> drained =
    drainDirectoryCompletionQueueInTransaction(
      database, sessionId, kDirectoryCompletionBatchSize, errorMessage);
  if (!drained.has_value())
  {
    if (completionResult != nullptr)
    {
      *completionResult = {};
    }
    if (membershipCheck != nullptr)
    {
      *membershipCheck = {};
    }
    database.rollback();
    return false;
  }
  processedQueueRows = qMax<qint64>(0, drained->queueRowsProcessed);
  completedDirectories = qMax<qint64>(0, drained->directoriesCompleted);
  drainCompletionNs = statementTimer.nsecsElapsed();
  statementTimer.restart();

  QSqlQuery touch(database);
  touch.prepare(QStringLiteral("UPDATE scan_discovery_sessions SET updated_ms = ? WHERE id = ?"));
  touch.bindValue(0, timestamp);
  touch.bindValue(1, sessionId);
  if (!touch.exec())
  {
    if (completionResult != nullptr)
    {
      *completionResult = {};
    }
    if (membershipCheck != nullptr)
    {
      *membershipCheck = {};
    }
    return rollback(database, touch, errorMessage);
  }
  touchSessionNs = statementTimer.nsecsElapsed();
  statementTimer.restart();
  if (manageTransaction && !database.commit())
  {
    if (completionResult != nullptr)
    {
      *completionResult = {};
    }
    if (membershipCheck != nullptr)
    {
      *membershipCheck = {};
    }
    return rollback(database, database.lastError().text(), errorMessage);
  }
  if (membershipCheck != nullptr)
  {
    // For an outer transaction this is a provisional receipt: the caller must
    // publish it only after its surrounding commit succeeds.
    *membershipCheck = localMembershipCheck;
  }
  if (completionResult != nullptr)
  {
    // For manageTransaction=false the caller owns the surrounding atomic
    // boundary and must publish this receipt only after its commit succeeds.
    // The result is nevertheless copied here so the caller does not need to
    // repeat any unbounded progress query.
    *completionResult = *drained;
  }
  commitNs = manageTransaction ? statementTimer.nsecsElapsed() : qint64{0};
  qCInfo(durableScanStateLog).noquote()
    << QStringLiteral(
         "{\"event\":\"candidate_completion_sql\",\"session_id\":%1,"
         "\"candidate_rows\":%2,\"affected_directories\":%3,"
         "\"updated_file_rows\":%4,\"updated_directory_rows\":%5,"
         "\"enqueued_completion_rows\":%6,\"processed_queue_rows\":%7,"
         "\"completed_directories\":%8,\"scratch_ns\":%9,"
         "\"stage_ids_ns\":%10,\"validate_jobs_ns\":%11,"
         "\"collect_affected_ns\":%12,\"validate_counters_ns\":%13,"
         "\"update_files_ns\":%14,\"update_directories_ns\":%15,"
         "\"enqueue_completion_ns\":%16,\"drain_completion_ns\":%17,"
         "\"touch_session_ns\":%18,\"commit_ns\":%19,"
         "\"membership_check_ns\":%20}")
         .arg(sessionId)
         .arg(requestedCount)
         .arg(affectedDirectoryCount)
         .arg(updatedFileRows)
         .arg(updatedDirectoryRows)
         .arg(enqueuedCompletionRows)
         .arg(processedQueueRows)
         .arg(completedDirectories)
         .arg(scratchNs)
         .arg(stageIdsNs)
         .arg(validateJobsNs)
         .arg(collectAffectedNs)
         .arg(validateCountersNs)
         .arg(updateFilesNs)
         .arg(updateDirectoriesNs)
         .arg(enqueueCompletionNs)
         .arg(drainCompletionNs)
         .arg(touchSessionNs)
         .arg(commitNs)
         .arg(membershipCheckNs);
  return true;
}

std::optional<DirectoryCompletionDrainResult>
  DurableScanState::drainDirectoryCompletionQueue(
    QSqlDatabase& database,
    const qint64 sessionId,
    const int maximumRows,
    QString* errorMessage,
    const bool manageTransaction)
{
  if (maximumRows <= 0 || maximumRows > kDirectoryCompletionBatchSize)
  {
    fail(QStringLiteral("The directory-completion drain size is invalid."), errorMessage);
    return std::nullopt;
  }
  if (manageTransaction && !database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  std::optional<DirectoryCompletionDrainResult> result =
    drainDirectoryCompletionQueueInTransaction(database, sessionId, maximumRows, errorMessage);
  if (!result.has_value())
  {
    if (manageTransaction)
    {
      database.rollback();
    }
    return std::nullopt;
  }
  if (manageTransaction && !database.commit())
  {
    rollback(database, database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  return result;
}

std::optional<DirectoryCompletionDrainResult>
  DurableScanState::repairDirectoryCompletionState(
    QSqlDatabase& database,
    const qint64 sessionId,
    const int maximumRows,
    QString* errorMessage)
{
  if (sessionId <= 0 || maximumRows <= 0 || maximumRows > kDirectoryCompletionBatchSize)
  {
    fail(QStringLiteral("The directory-completion repair request is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto failRepair = [&](const QString& message) -> std::optional<DirectoryCompletionDrainResult> {
    rollback(database, message, errorMessage);
    return std::nullopt;
  };

  QSqlQuery scratch(database);
  if (
    !scratch.exec(QStringLiteral(
      "CREATE TEMP TABLE IF NOT EXISTS dedup_directory_counter_repairs("
      "directory_id INTEGER PRIMARY KEY) WITHOUT ROWID"))
    || !scratch.exec(QStringLiteral("DELETE FROM temp.dedup_directory_counter_repairs")))
  {
    return failRepair(scratch.lastError().text());
  }

  // Missing queue edges are repairable only when the directory is ready for
  // the drain. Otherwise the same first page of waiting parents is queued,
  // rejected and removed forever, starving ready leaves beyond that page.
  // Counter mismatches still need repair regardless of child readiness.
  QSqlQuery select(database);
  select.prepare(QStringLiteral(
    "INSERT INTO temp.dedup_directory_counter_repairs(directory_id) "
    "SELECT directory.id FROM scan_discovery_dirs AS directory "
    "WHERE directory.session_id=? AND directory.state=2 "
    "AND (directory.pending_file_jobs<>("
    "SELECT COUNT(*) FROM scan_discovery_files AS file "
    "WHERE file.directory_id=directory.id AND file.state IN(0,1))+("
    "SELECT COUNT(*) FROM scan_discovery_file_spool AS spool "
    "WHERE spool.session_id=directory.session_id AND spool.directory_id=directory.id) "
    "OR (directory.pending_file_jobs=0 "
    "AND NOT EXISTS(SELECT 1 FROM scan_directory_completion_queue AS queued "
    "WHERE queued.session_id=directory.session_id AND queued.directory_id=directory.id) "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
    "WHERE child.parent_directory_id=directory.id AND child.state<3))) "
    "ORDER BY directory.id LIMIT ?"));
  select.bindValue(0, sessionId);
  select.bindValue(1, maximumRows);
  if (!select.exec())
  {
    return failRepair(select.lastError().text());
  }
  const qint64 repairedCount = qMax<qint64>(0, select.numRowsAffected());

  if (repairedCount > 0)
  {
    QSqlQuery repair(database);
    repair.prepare(QStringLiteral(
      "UPDATE scan_discovery_dirs SET pending_file_jobs=("
      "SELECT COUNT(*) FROM scan_discovery_files AS file "
      "WHERE file.directory_id=scan_discovery_dirs.id AND file.state IN(0,1))+("
      "SELECT COUNT(*) FROM scan_discovery_file_spool AS spool "
      "WHERE spool.session_id=scan_discovery_dirs.session_id "
      "AND spool.directory_id=scan_discovery_dirs.id) "
      "WHERE session_id=? AND state=2 AND id IN("
      "SELECT directory_id FROM temp.dedup_directory_counter_repairs)"));
    repair.bindValue(0, sessionId);
    if (!repair.exec() || repair.numRowsAffected() != repairedCount)
    {
      return failRepair(
        repair.lastError().text().isEmpty()
          ? QStringLiteral("A directory changed during bounded completion repair.")
          : repair.lastError().text());
    }

    QSqlQuery enqueue(database);
    enqueue.prepare(QStringLiteral(
      "INSERT OR IGNORE INTO scan_directory_completion_queue("
      "session_id,directory_id,queued_ms) "
      "SELECT directory.session_id,directory.id,? "
      "FROM temp.dedup_directory_counter_repairs AS repair "
      "CROSS JOIN scan_discovery_dirs AS directory "
      "WHERE directory.id=repair.directory_id AND directory.session_id=? "
      "AND directory.state=2 "
      "AND directory.pending_file_jobs=0"));
    enqueue.bindValue(0, nowMs());
    enqueue.bindValue(1, sessionId);
    if (!enqueue.exec())
    {
      return failRepair(enqueue.lastError().text());
    }
  }

  std::optional<DirectoryCompletionDrainResult> result =
    drainDirectoryCompletionQueueInTransaction(database, sessionId, maximumRows, errorMessage);
  if (!result.has_value())
  {
    database.rollback();
    return std::nullopt;
  }
  result->directoriesRepaired = repairedCount;

  QSqlQuery remainingRepairs(database);
  remainingRepairs.prepare(QStringLiteral(
    "SELECT 1 FROM scan_discovery_dirs AS directory "
    "WHERE directory.session_id=? AND directory.state=2 "
    "AND (directory.pending_file_jobs<>("
    "SELECT COUNT(*) FROM scan_discovery_files AS file "
    "WHERE file.directory_id=directory.id AND file.state IN(0,1))+("
    "SELECT COUNT(*) FROM scan_discovery_file_spool AS spool "
    "WHERE spool.session_id=directory.session_id AND spool.directory_id=directory.id) "
    "OR (directory.pending_file_jobs=0 "
    "AND NOT EXISTS(SELECT 1 FROM scan_directory_completion_queue AS queued "
    "WHERE queued.session_id=directory.session_id AND queued.directory_id=directory.id) "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
    "WHERE child.parent_directory_id=directory.id AND child.state<3))) LIMIT 1"));
  remainingRepairs.bindValue(0, sessionId);
  if (!remainingRepairs.exec())
  {
    return failRepair(remainingRepairs.lastError().text());
  }
  result->moreRemaining = result->moreRemaining || remainingRepairs.next();
  if (!database.commit())
  {
    rollback(database, database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  return result;
}

bool DurableScanState::returnLeasedFileJobs(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<qint64>& leasedIds,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (sessionId <= 0)
  {
    return fail(QStringLiteral("The durable scan session is invalid."), errorMessage);
  }
  if (leasedIds.isEmpty())
  {
    return true;
  }
  const QSet<qint64> uniqueIds(leasedIds.cbegin(), leasedIds.cend());
  if (uniqueIds.size() != leasedIds.size()
      || std::any_of(leasedIds.cbegin(), leasedIds.cend(), [](const qint64 id) { return id <= 0; }))
  {
    return fail(
      QStringLiteral("The returned file batch contains duplicate or invalid identifiers."),
      errorMessage);
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const qint64 timestamp = nowMs();
  for (qsizetype offset = 0; offset < leasedIds.size(); offset += kDiscoveryFileCommitBatchSize)
  {
    const QVector<qint64> page = leasedIds.mid(
      offset, qMin<qsizetype>(kDiscoveryFileCommitBatchSize, leasedIds.size() - offset));
    if (!bindIdsAndExecute(
          database,
          QStringLiteral(
            "UPDATE scan_discovery_files SET state=0,retry_count=retry_count+1,updated_ms=? "
            "WHERE session_id=? AND state=1 AND id IN (%1)"),
          sessionId,
          page,
          {timestamp},
          errorMessage))
    {
      if (manageTransaction)
      {
        database.rollback();
      }
      return false;
    }
  }
  QSqlQuery touch(database);
  touch.prepare(QStringLiteral("UPDATE scan_discovery_sessions SET updated_ms=? WHERE id=?"));
  touch.bindValue(0, timestamp);
  touch.bindValue(1, sessionId);
  if (!touch.exec())
  {
    if (manageTransaction)
    {
      return rollback(database, touch, errorMessage);
    }
    return fail(touch, errorMessage);
  }
  if (manageTransaction && !database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::returnOutstandingLeases(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_dirs WHERE parent_directory_id IN ("
    "SELECT id FROM scan_discovery_dirs WHERE session_id = ? AND state = 1 AND cloud_backed=0)"));
  query.bindValue(0, sessionId);
  if (!query.exec())
  {
    return rollback(database, query, errorMessage);
  }
  query.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_files WHERE directory_id IN ("
    "SELECT id FROM scan_discovery_dirs WHERE session_id = ? AND state = 1 AND cloud_backed=0)"));
  query.bindValue(0, sessionId);
  if (!query.exec())
  {
    return rollback(database, query, errorMessage);
  }
  query.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_file_spool WHERE session_id = ? AND directory_id IN ("
    "SELECT id FROM scan_discovery_dirs WHERE session_id = ? AND state = 1 AND cloud_backed=0)"));
  query.bindValue(0, sessionId);
  query.bindValue(1, sessionId);
  if (!query.exec())
  {
    return rollback(database, query, errorMessage);
  }
  query.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET state = 0, lease_token = NULL, "
    "pending_file_jobs = CASE WHEN cloud_backed=1 THEN pending_file_jobs ELSE 0 END, "
    "retry_count = retry_count + 1 WHERE session_id = ? AND state = 1"));
  query.bindValue(0, sessionId);
  if (!query.exec())
  {
    return rollback(database, query, errorMessage);
  }
  query.prepare(QStringLiteral(
    "UPDATE scan_discovery_files SET state = 0, retry_count = retry_count + 1, updated_ms = ? "
    "WHERE session_id = ? AND state = 1"));
  query.bindValue(0, nowMs());
  query.bindValue(1, sessionId);
  if (!query.exec())
  {
    return rollback(database, query, errorMessage);
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::restartScope(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int scopeOrdinal,
  const int newGeneration,
  const QByteArray& rootFileId,
  const QByteArray& volumeKey,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (newGeneration <= 0 || !validIdentity(rootFileId, 16) || volumeKey.isEmpty())
  {
    return fail(QStringLiteral("The replacement scope identity is invalid."), errorMessage);
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  QSqlQuery currentPlan(database);
  currentPlan.prepare(QStringLiteral(
    "SELECT generation,candidate_plan_state,candidate_count_valid "
    "FROM scan_discovery_sessions WHERE id=? AND state<>6"));
  currentPlan.bindValue(0, sessionId);
  if (!currentPlan.exec() || !currentPlan.next())
  {
    return rollback(
      database,
      currentPlan.lastError().text().isEmpty()
        ? QStringLiteral("The replacement discovery session was not found.")
        : currentPlan.lastError().text(),
      errorMessage);
  }
  const int currentGeneration = currentPlan.value(0).toInt();
  const auto currentPlanState = static_cast<DiscoveryCandidatePlanState>(
    qBound(0, currentPlan.value(1).toInt(), 2));
  const bool currentCountValid = currentPlan.value(2).toBool();
  currentPlan.finish();
  QSqlQuery existingScope(database);
  existingScope.prepare(QStringLiteral(
    "SELECT volume_key FROM scan_discovery_scopes "
    "WHERE session_id=? AND scope_kind=0 AND ordinal=?"));
  existingScope.bindValue(0, sessionId);
  existingScope.bindValue(1, scopeOrdinal);
  if (!existingScope.exec() || !existingScope.next())
  {
    return rollback(
      database,
      existingScope.lastError().text().isEmpty()
        ? QStringLiteral("The replacement discovery scope was not found.")
        : existingScope.lastError().text(),
      errorMessage);
  }
  const QByteArray previousVolumeKey = existingScope.value(0).toByteArray();
  existingScope.finish();
  if (newGeneration < currentGeneration)
  {
    return rollback(
      database,
      QStringLiteral("A stale discovery generation cannot restart a scope."),
      errorMessage);
  }
  const bool startsNewPlanGeneration = newGeneration > currentGeneration;
  if (
    !startsNewPlanGeneration
    && (currentPlanState != DiscoveryCandidatePlanState::Open || !currentCountValid))
  {
    return rollback(
      database,
      QStringLiteral("Restarting a settled scope requires a new discovery generation."),
      errorMessage);
  }
  QSqlQuery remove(database);
  remove.prepare(
    QStringLiteral("DELETE FROM scan_discovery_dirs WHERE session_id = ? AND scope_ordinal = ?"));
  remove.bindValue(0, sessionId);
  remove.bindValue(1, scopeOrdinal);
  if (!remove.exec())
  {
    return rollback(database, remove, errorMessage);
  }
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "UPDATE scan_discovery_scopes SET root_file_id = ?, volume_key = ?, enabled = 1 "
    "WHERE session_id = ? AND scope_kind = 0 AND ordinal = ?"));
  scope.bindValue(0, rootFileId);
  scope.bindValue(1, volumeKey);
  scope.bindValue(2, sessionId);
  scope.bindValue(3, scopeOrdinal);
  if (!scope.exec() || scope.numRowsAffected() != 1)
  {
    return rollback(
      database,
      scope.lastError().text().isEmpty() ? QStringLiteral("Discovery scope was not found.")
                                         : scope.lastError().text(),
      errorMessage);
  }
  QSqlQuery seed(database);
  seed.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id, scope_ordinal, generation, relative_path, relative_path_key, volume_key, "
    "directory_file_id, state) VALUES(?, ?, ?, '', ?, ?, ?, 0)"));
  seed.bindValue(0, sessionId);
  seed.bindValue(1, scopeOrdinal);
  seed.bindValue(2, newGeneration);
  seed.bindValue(3, QByteArray(1, '\0'));
  seed.bindValue(4, volumeKey);
  seed.bindValue(5, rootFileId);
  if (!seed.exec())
  {
    return rollback(database, seed, errorMessage);
  }
  // A fallback traversal supersedes queued journal work for this volume, but
  // it must never advance the cursor past those unapplied records. Retire the
  // queue and collapse the provisional fence back to the last committed
  // cursor; reconciliation after the fallback will read the interval again.
  QSqlQuery retireChanges(database);
  retireChanges.prepare(QStringLiteral(
    "UPDATE scan_change_queue SET state = 2 "
    "WHERE session_id = ? AND volume_key = ? AND state = 0"));
  retireChanges.bindValue(0, sessionId);
  retireChanges.bindValue(1, volumeKey);
  if (!retireChanges.exec())
  {
    return rollback(database, retireChanges, errorMessage);
  }
  QSqlQuery resetVolume(database);
  resetVolume.prepare(QStringLiteral(
    "UPDATE scan_discovery_volumes SET fence_usn = cursor_usn, state = 1 "
    "WHERE session_id = ? AND volume_key = ?"));
  resetVolume.bindValue(0, sessionId);
  resetVolume.bindValue(1, volumeKey);
  if (!resetVolume.exec())
  {
    return rollback(database, resetVolume, errorMessage);
  }
  QVector<QByteArray> restartedVolumeKeys{volumeKey};
  if (!previousVolumeKey.isEmpty() && previousVolumeKey != volumeKey)
  {
    restartedVolumeKeys.push_back(previousVolumeKey);
  }
  if (!retireJournalMaterializationForRestart(
        database,
        sessionId,
        restartedVolumeKeys,
        startsNewPlanGeneration,
        newGeneration,
        errorMessage))
  {
    return rollback(database, QStringLiteral("The journal materialization witness could not be retired."), errorMessage);
  }
  QSqlQuery session(database);
  session.prepare(
    startsNewPlanGeneration
      ? QStringLiteral(
          "UPDATE scan_discovery_sessions SET generation=?, coverage_state=0, "
          "completed_ms=NULL, state=0, candidate_plan_state=0, "
          "candidate_count_valid=1, discovered_candidates=0, "
          "unique_checked_count=0, unique_checked_count_valid=1, updated_ms=? WHERE id=?")
      : QStringLiteral(
          "UPDATE scan_discovery_sessions SET coverage_state=0, completed_ms=NULL, "
          "state=0, unique_checked_count=0, unique_checked_count_valid=0, "
          "updated_ms=? WHERE id=?"));
  int sessionBind = 0;
  if (startsNewPlanGeneration)
  {
    session.bindValue(sessionBind++, newGeneration);
  }
  session.bindValue(sessionBind++, nowMs());
  session.bindValue(sessionBind, sessionId);
  if (!session.exec() || session.numRowsAffected() != 1)
  {
    return rollback(
      database,
      session.lastError().text().isEmpty()
        ? QStringLiteral("The replacement discovery session was not found.")
        : session.lastError().text(),
      errorMessage);
  }
  if (!manageTransaction)
  {
    return true;
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::restartIncompleteTraversalScope(
  QSqlDatabase& database,
  const qint64 sessionId,
  const qint64 issueId,
  const int scopeOrdinal,
  const QByteArray& expectedScopePathKey,
  const QByteArray& rootFileId,
  const QByteArray& volumeKey,
  QString* errorMessage)
{
  if (
    sessionId <= 0 || issueId <= 0 || scopeOrdinal < 0 || expectedScopePathKey.isEmpty()
    || !validIdentity(rootFileId, 16) || !validIdentity(volumeKey, 8))
  {
    return fail(QStringLiteral("The incomplete traversal restart request is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }

  QSqlQuery issue(database);
  issue.prepare(QStringLiteral(
    "SELECT issue.session_id,issue.scope_ordinal,issue.scope_path_key,"
    "issue.reason_category,issue.resolution,scope.scope_kind,scope.enabled,scope.path_key,"
    "scope.root_file_id,scope.root_volume_serial,scope.volume_key,"
    "volume.volume_key,volume.volume_serial,"
    "session.generation,session.state,session.candidate_plan_state,"
    "session.candidate_count_valid "
    "FROM scan_directory_issues AS issue "
    "JOIN scan_discovery_scopes AS scope "
    "ON scope.session_id=issue.session_id AND scope.scope_kind=0 "
    "AND scope.ordinal=issue.scope_ordinal "
    "LEFT JOIN scan_discovery_volumes AS volume "
    "ON volume.session_id=scope.session_id AND volume.volume_key=scope.volume_key "
    "JOIN scan_discovery_sessions AS session ON session.id=issue.session_id "
    "WHERE issue.id=? AND issue.session_id=? AND issue.scope_ordinal=?"));
  issue.bindValue(0, issueId);
  issue.bindValue(1, sessionId);
  issue.bindValue(2, scopeOrdinal);
  if (!issue.exec() || !issue.next())
  {
    return rollback(
      database,
      issue.lastError().text().isEmpty()
        ? QStringLiteral("The incomplete traversal issue is no longer available.")
        : issue.lastError().text(),
      errorMessage);
  }

  const QByteArray persistedRootVolumeSerial = issue.value(9).toByteArray();
  const QByteArray persistedScopeVolumeKey = issue.value(10).toByteArray();
  const QByteArray persistedVolumeKey = issue.value(11).toByteArray();
  const QByteArray persistedVolumeSerial = issue.value(12).toByteArray();
  const bool hasMatchingVolume =
    !issue.value(11).isNull() && !issue.value(12).isNull()
    && persistedVolumeKey == persistedScopeVolumeKey
    && persistedRootVolumeSerial.size() == 8
    && persistedVolumeSerial.size() == 8
    && persistedRootVolumeSerial == persistedVolumeSerial;
  const bool issueMatches =
    issue.value(0).toLongLong() == sessionId && issue.value(1).toInt() == scopeOrdinal
    && issue.value(2).toByteArray() == expectedScopePathKey
    && issue.value(3).toInt() == static_cast<int>(DirectoryIssueReasonCategory::IncompleteTraversal)
    && issue.value(4).toInt() == static_cast<int>(DirectoryIssueResolution::Active)
    && issue.value(5).toInt() == 0 && issue.value(6).toBool()
    && issue.value(7).toByteArray() == expectedScopePathKey
    && issue.value(8).toByteArray() == rootFileId
    && persistedRootVolumeSerial == volumeKey
    && persistedScopeVolumeKey == volumeKey && hasMatchingVolume
    && persistedVolumeKey == volumeKey && persistedVolumeSerial == volumeKey;
  const int currentGeneration = issue.value(13).toInt();
  const int sessionState = issue.value(14).toInt();
  const auto planState = static_cast<DiscoveryCandidatePlanState>(
    qBound(0, issue.value(15).toInt(), 2));
  const bool candidateCountValid = issue.value(16).toBool();
  issue.finish();
  if (!hasMatchingVolume)
  {
    return rollback(
      database,
      QStringLiteral("The repaired location's volume is no longer part of this scan plan."),
      errorMessage);
  }
  if (!issueMatches)
  {
    return rollback(
      database,
      QStringLiteral("The incomplete traversal issue is stale or no longer belongs to this scan location."),
      errorMessage);
  }
  if (
    currentGeneration <= 0 || currentGeneration == std::numeric_limits<int>::max()
    || sessionState < static_cast<int>(DiscoverySessionState::BaselineDiscovery)
    || sessionState > static_cast<int>(DiscoverySessionState::FallbackTraversal))
  {
    return rollback(
      database,
      QStringLiteral("The discovery session is no longer resumable."),
      errorMessage);
  }
  // Keep the session generation unchanged.  A generation rollover resets the
  // session-wide candidate count and would make unrelated scopes appear to
  // lose their already discovered membership.  If the plan is already
  // settled or invalid, a fresh baseline is the only honest recovery path.
  if (planState != DiscoveryCandidatePlanState::Open || !candidateCountValid)
  {
    return rollback(
      database,
      QStringLiteral(
        "The current candidate plan cannot be changed without a fresh scan baseline."),
      errorMessage);
  }

  QSqlQuery leases(database);
  // A volume in state=1 is a durable pass marker, not a lease.  In
  // particular, cancellation of a fallback pass deliberately leaves the
  // volume marker active so recovery can distinguish it from a clean journal
  // cursor.  The directory/file rows are the actual serialized work leases;
  // the AppController gate and this writer transaction cover the in-process
  // operation boundary. Unlike baseline retirement, this explicit repair
  // preserves the session and safely replays its journal boundary below.
  // Cumulative admission history is not outstanding work either.
  leases.prepare(QStringLiteral(
    "SELECT EXISTS("
    "SELECT 1 FROM scan_discovery_dirs WHERE session_id=? AND state=1 "
    "UNION ALL SELECT 1 FROM scan_discovery_files WHERE session_id=? AND state=1)"));
  leases.bindValue(0, sessionId);
  leases.bindValue(1, sessionId);
  if (!leases.exec() || !leases.next())
  {
    return rollback(database, leases, errorMessage);
  }
  if (leases.value(0).toBool())
  {
    return rollback(
      database,
      QStringLiteral("The location cannot be restarted while durable scan work is active."),
      errorMessage);
  }

  QSqlQuery sharedVolume(database);
  sharedVolume.prepare(QStringLiteral(
    "SELECT EXISTS(SELECT 1 FROM scan_discovery_scopes "
    "WHERE session_id=? AND scope_kind=0 AND enabled=1 "
    "AND ordinal<>? AND (volume_key=? OR root_volume_serial=?))"));
  sharedVolume.bindValue(0, sessionId);
  sharedVolume.bindValue(1, scopeOrdinal);
  sharedVolume.bindValue(2, volumeKey);
  sharedVolume.bindValue(3, volumeKey);
  if (!sharedVolume.exec() || !sharedVolume.next())
  {
    return rollback(database, sharedVolume, errorMessage);
  }
  if (sharedVolume.value(0).toBool())
  {
    return rollback(
      database,
      QStringLiteral(
        "The scan location shares a physical volume with another enabled location; "
        "start a fresh scan baseline."),
      errorMessage);
  }

  const qint64 retryTimestamp = nowMs();
  QSqlQuery retryIssue(database);
  retryIssue.prepare(QStringLiteral(
    "UPDATE scan_directory_issues SET retry_count=retry_count+1,last_retry_ms=? "
    "WHERE id=? AND session_id=? AND scope_ordinal=? AND scope_path_key=? "
    "AND reason_category=? AND resolution=?"));
  retryIssue.bindValue(0, retryTimestamp);
  retryIssue.bindValue(1, issueId);
  retryIssue.bindValue(2, sessionId);
  retryIssue.bindValue(3, scopeOrdinal);
  retryIssue.bindValue(4, expectedScopePathKey);
  retryIssue.bindValue(5, static_cast<int>(DirectoryIssueReasonCategory::IncompleteTraversal));
  retryIssue.bindValue(6, static_cast<int>(DirectoryIssueResolution::Active));
  if (!retryIssue.exec() || retryIssue.numRowsAffected() != 1)
  {
    return rollback(
      database,
      retryIssue.lastError().text().isEmpty()
        ? QStringLiteral("The incomplete traversal issue changed before it could be restarted.")
        : retryIssue.lastError().text(),
      errorMessage);
  }

  // The candidate membership ledger is session-wide, while this action
  // replaces only one scope's traversal.  Remove the current-generation
  // members covered by the restarted root and debit exactly those rows from
  // the session count before seeding the replacement frontier.  Retaining
  // them would leave deleted files in the plan; resetting the whole session
  // count would discard unrelated scopes.
  const std::optional<CompactMembershipScopeRange> scopeRange =
    DurableScanState::compactMembershipScopeRange(expectedScopePathKey);
  if (!scopeRange.has_value())
  {
    return rollback(
      database,
      QStringLiteral("The scan location has no finite membership key range."),
      errorMessage);
  }
  const CompactMembershipKeyParts exactParts =
    DurableScanState::compactMembershipKeyParts(expectedScopePathKey);

  // Included scopes are normally de-overlapped by AppController when they
  // are configured.  Keep the durable action safe for corrupt plans:
  // a path-key membership row has no owning scope, so a prefix delete would
  // otherwise erase the independent membership of a nested or containing
  // included scope.  Refuse the narrow restart in that case and let the
  // existing fresh-baseline path reconcile the complete contract.
  QSqlQuery overlappingScopes(database);
  overlappingScopes.prepare(QStringLiteral(
    "SELECT path_key FROM scan_discovery_scopes "
    "WHERE session_id=? AND scope_kind=0 AND enabled=1 AND ordinal<>?"));
  overlappingScopes.bindValue(0, sessionId);
  overlappingScopes.bindValue(1, scopeOrdinal);
  if (!overlappingScopes.exec())
  {
    return rollback(database, overlappingScopes, errorMessage);
  }
  while (overlappingScopes.next())
  {
    const QByteArray otherScopePathKey = overlappingScopes.value(0).toByteArray();
    if (otherScopePathKey.isEmpty())
    {
      return rollback(
        database,
        QStringLiteral("An enabled scan location has an invalid durable path identity."),
        errorMessage);
    }
    const auto isContained = [](const QByteArray& parent, const QByteArray& child) {
      if (parent == child)
      {
        return true;
      }
      if (child.size() <= parent.size() || !child.startsWith(parent))
      {
        return false;
      }
      // Drive and UNC-root keys already end at a component boundary (the
      // UTF-16LE slash terminator).  Non-root keys need the boundary in the
      // child to avoid treating e.g. C:/scope2 as inside C:/scope.
      const QByteArray componentBoundary = QByteArray::fromHex("2F00");
      return parent.endsWith(componentBoundary)
             || child.mid(parent.size(), componentBoundary.size()) == componentBoundary;
    };
    if (
      isContained(expectedScopePathKey, otherScopePathKey)
      || isContained(otherScopePathKey, expectedScopePathKey))
    {
      return rollback(
        database,
        QStringLiteral(
          "The scan location overlaps another enabled location; start a fresh scan baseline."),
        errorMessage);
    }
  }
  if (overlappingScopes.lastError().isValid())
  {
    return rollback(database, overlappingScopes, errorMessage);
  }
  overlappingScopes.finish();

  QSqlQuery removeMembership(database);
  removeMembership.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_candidate_membership "
    "WHERE session_id=? AND plan_generation=? AND ("
    "prefix_id IN ("
    "SELECT id FROM scan_discovery_membership_prefixes WHERE session_id=? AND dir_key=? "
    "UNION "
    "SELECT id FROM scan_discovery_membership_prefixes WHERE session_id=? AND dir_key>=? AND dir_key<?"
    ") OR ("
    "prefix_id=(SELECT id FROM scan_discovery_membership_prefixes WHERE session_id=? AND dir_key=?) "
    "AND leaf_hash=?))"));
  removeMembership.bindValue(0, sessionId);
  removeMembership.bindValue(1, currentGeneration);
  removeMembership.bindValue(2, sessionId);
  removeMembership.bindValue(3, nonNullMembershipText(scopeRange->exactDirKey));
  removeMembership.bindValue(4, sessionId);
  removeMembership.bindValue(5, nonNullMembershipText(scopeRange->subRangeStart));
  removeMembership.bindValue(6, nonNullMembershipText(scopeRange->subRangeEnd));
  removeMembership.bindValue(7, sessionId);
  removeMembership.bindValue(8, nonNullMembershipText(exactParts.dirKey));
  removeMembership.bindValue(9, exactParts.leafHash);
  if (!removeMembership.exec())
  {
    return rollback(database, removeMembership, errorMessage);
  }
  const qint64 removedMembership = (std::max<qint64>)(0, removeMembership.numRowsAffected());
  QSqlQuery prunePrefixes(database);
  prunePrefixes.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_membership_prefixes "
    "WHERE session_id=? "
    "AND (dir_key=? OR (dir_key>=? AND dir_key<?)) "
    "AND NOT EXISTS(SELECT 1 FROM scan_discovery_candidate_membership AS member "
    "WHERE member.session_id=scan_discovery_membership_prefixes.session_id "
    "AND member.prefix_id=scan_discovery_membership_prefixes.id)"));
  prunePrefixes.bindValue(0, sessionId);
  prunePrefixes.bindValue(1, nonNullMembershipText(scopeRange->exactDirKey));
  prunePrefixes.bindValue(2, nonNullMembershipText(scopeRange->subRangeStart));
  prunePrefixes.bindValue(3, nonNullMembershipText(scopeRange->subRangeEnd));
  if (!prunePrefixes.exec())
  {
    return rollback(database, prunePrefixes, errorMessage);
  }
  if (removedMembership > 0)
  {
    QSqlQuery updateCount(database);
    updateCount.prepare(QStringLiteral(
      "UPDATE scan_discovery_sessions SET discovered_candidates=discovered_candidates-?, "
      "updated_ms=? WHERE id=? AND generation=? AND state<>6 "
      "AND discovered_candidates>=?"));
    updateCount.bindValue(0, removedMembership);
    updateCount.bindValue(1, nowMs());
    updateCount.bindValue(2, sessionId);
    updateCount.bindValue(3, currentGeneration);
    updateCount.bindValue(4, removedMembership);
    if (!updateCount.exec() || updateCount.numRowsAffected() != 1)
    {
      return rollback(
        database,
        updateCount.lastError().text().isEmpty()
          ? QStringLiteral("The candidate plan count could not be updated for the restarted location.")
          : updateCount.lastError().text(),
        errorMessage);
    }
  }

  QString restartError;
  if (!DurableScanState::restartScope(
        database,
        sessionId,
        scopeOrdinal,
        currentGeneration,
        rootFileId,
        volumeKey,
        &restartError,
        false))
  {
    return rollback(
      database,
      restartError.isEmpty() ? QStringLiteral("The scan location could not be restarted.")
                             : restartError,
      errorMessage);
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::restartSubtree(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int scopeOrdinal,
  const int newGeneration,
  const QString& relativePath,
  const QByteArray& relativePathKey,
  const QByteArray& directoryFileId,
  const QByteArray& volumeKey,
  QString* errorMessage,
  const bool cloudBacked)
{
  if (
    sessionId <= 0 || scopeOrdinal < 0 || newGeneration <= 0 || relativePath.isEmpty()
    || relativePathKey.isEmpty() || !validIdentity(directoryFileId, 16) || volumeKey.isEmpty())
  {
    return fail(QStringLiteral("The replacement subtree identity is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  QSqlQuery currentPlan(database);
  currentPlan.prepare(QStringLiteral(
    "SELECT generation,candidate_plan_state,candidate_count_valid "
    "FROM scan_discovery_sessions WHERE id=? AND state<>6"));
  currentPlan.bindValue(0, sessionId);
  if (!currentPlan.exec() || !currentPlan.next())
  {
    return rollback(
      database,
      currentPlan.lastError().text().isEmpty()
        ? QStringLiteral("The replacement subtree session was not found.")
        : currentPlan.lastError().text(),
      errorMessage);
  }
  const int currentGeneration = currentPlan.value(0).toInt();
  const auto currentPlanState = static_cast<DiscoveryCandidatePlanState>(
    qBound(0, currentPlan.value(1).toInt(), 2));
  const bool currentCountValid = currentPlan.value(2).toBool();
  currentPlan.finish();
  if (newGeneration < currentGeneration)
  {
    return rollback(
      database,
      QStringLiteral("A stale discovery generation cannot restart a subtree."),
      errorMessage);
  }
  const bool startsNewPlanGeneration = newGeneration > currentGeneration;
  if (
    !startsNewPlanGeneration
    && (currentPlanState != DiscoveryCandidatePlanState::Open || !currentCountValid))
  {
    return rollback(
      database,
      QStringLiteral("Restarting a settled subtree requires a new discovery generation."),
      errorMessage);
  }

  // Replaying a journal fallback in the same open generation must actually
  // replace a completed prefix. INSERT OR IGNORE could otherwise retain its
  // terminal state and silently do no traversal. Never invalidate live owners.
  QSqlQuery ownership(database);
  ownership.prepare(QStringLiteral(
    "WITH RECURSIVE subtree(id) AS ("
    "SELECT id FROM scan_discovery_dirs WHERE session_id=? AND scope_ordinal=? "
    "AND generation=? AND relative_path_key=? UNION ALL "
    "SELECT child.id FROM scan_discovery_dirs AS child JOIN subtree "
    "ON child.parent_directory_id=subtree.id) "
    "SELECT 1 FROM subtree JOIN scan_discovery_dirs AS directory ON directory.id=subtree.id "
    "WHERE directory.state=1 OR EXISTS(SELECT 1 FROM scan_discovery_files AS file "
    "WHERE file.directory_id=directory.id AND file.state=1) LIMIT 1"));
  ownership.bindValue(0, sessionId);
  ownership.bindValue(1, scopeOrdinal);
  ownership.bindValue(2, newGeneration);
  ownership.bindValue(3, relativePathKey);
  if (!ownership.exec())
    return rollback(database, ownership, errorMessage);
  if (ownership.next())
    return rollback(database, QStringLiteral("The replacement subtree still has active leases."), errorMessage);
  if (ownership.lastError().isValid())
    return rollback(database, ownership, errorMessage);
  ownership.finish();
  QSqlQuery remove(database);
  remove.prepare(QStringLiteral(
    "DELETE FROM scan_discovery_dirs WHERE session_id=? AND scope_ordinal=? "
    "AND generation=? AND relative_path_key=?"));
  remove.bindValue(0, sessionId);
  remove.bindValue(1, scopeOrdinal);
  remove.bindValue(2, newGeneration);
  remove.bindValue(3, relativePathKey);
  if (!remove.exec())
    return rollback(database, remove, errorMessage);
  QSqlQuery seed(database);
  seed.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_dirs("
    "session_id, scope_ordinal, generation, relative_path, relative_path_key, volume_key, "
    "directory_file_id, state, cloud_backed) VALUES(?, ?, ?, ?, ?, ?, ?, 0, ?)"));
  seed.bindValue(0, sessionId);
  seed.bindValue(1, scopeOrdinal);
  seed.bindValue(2, newGeneration);
  seed.bindValue(3, relativePath);
  seed.bindValue(4, relativePathKey);
  seed.bindValue(5, volumeKey);
  seed.bindValue(6, directoryFileId);
  seed.bindValue(7, cloudBacked);
  if (!seed.exec())
  {
    return rollback(database, seed, errorMessage);
  }

  // Reconciliation must replay from the last committed cursor after the
  // subtree has drained. Queue rows are retired without advancing that cursor.
  QSqlQuery retireChanges(database);
  retireChanges.prepare(QStringLiteral(
    "UPDATE scan_change_queue SET state = 2 "
    "WHERE session_id = ? AND volume_key = ? AND state = 0"));
  retireChanges.bindValue(0, sessionId);
  retireChanges.bindValue(1, volumeKey);
  if (!retireChanges.exec())
  {
    return rollback(database, retireChanges, errorMessage);
  }
  QSqlQuery resetVolume(database);
  resetVolume.prepare(QStringLiteral(
    "UPDATE scan_discovery_volumes SET fence_usn = cursor_usn, state = 1 "
    "WHERE session_id = ? AND volume_key = ?"));
  resetVolume.bindValue(0, sessionId);
  resetVolume.bindValue(1, volumeKey);
  if (!resetVolume.exec() || resetVolume.numRowsAffected() != 1)
  {
    return rollback(
      database,
      resetVolume.lastError().text().isEmpty()
        ? QStringLiteral("The replacement subtree volume was not found.")
        : resetVolume.lastError().text(),
      errorMessage);
  }
  if (!retireJournalMaterializationForRestart(
        database,
        sessionId,
        {volumeKey},
        startsNewPlanGeneration,
        newGeneration,
        errorMessage))
  {
    return rollback(database, QStringLiteral("The journal materialization witness could not be retired."), errorMessage);
  }
  QSqlQuery session(database);
  session.prepare(
    startsNewPlanGeneration
      ? QStringLiteral(
          "UPDATE scan_discovery_sessions SET generation=?, coverage_state=0, "
          "completed_ms=NULL, state=0, candidate_plan_state=0, "
          "candidate_count_valid=1, discovered_candidates=0, "
          "unique_checked_count=0, unique_checked_count_valid=1, updated_ms=? WHERE id=?")
      : QStringLiteral(
          "UPDATE scan_discovery_sessions SET coverage_state=0, completed_ms=NULL, "
          "state=0, unique_checked_count=0, unique_checked_count_valid=0, "
          "updated_ms=? WHERE id=?"));
  int sessionBind = 0;
  if (startsNewPlanGeneration)
  {
    session.bindValue(sessionBind++, newGeneration);
  }
  session.bindValue(sessionBind++, nowMs());
  session.bindValue(sessionBind, sessionId);
  if (!session.exec() || session.numRowsAffected() != 1)
  {
    return rollback(
      database,
      session.lastError().text().isEmpty()
        ? QStringLiteral("The replacement subtree session was not found.")
        : session.lastError().text(),
      errorMessage);
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::transitionMediaMode(
  QSqlDatabase& database,
  const qint64 sessionId,
  const MediaMode newMode,
  const QByteArray& newConfigurationDigest,
  QString* errorMessage)
{
  const int newModeValue = static_cast<int>(newMode);
  if (sessionId <= 0 || newConfigurationDigest.size() != 32 || newModeValue < 0 || newModeValue > 2)
  {
    return fail(QStringLiteral("The media-mode transition is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }

  QSqlQuery session(database);
  session.prepare(QStringLiteral("SELECT media_mode FROM scan_discovery_sessions WHERE id = ?"));
  session.bindValue(0, sessionId);
  if (!session.exec() || !session.next())
  {
    return rollback(
      database,
      session.lastError().text().isEmpty() ? QStringLiteral("Discovery session was not found.")
                                           : session.lastError().text(),
      errorMessage);
  }
  const auto oldMode = static_cast<MediaMode>(session.value(0).toInt());

  QSqlQuery active(database);
  active.prepare(QStringLiteral(
    "SELECT "
    "(SELECT COUNT(*) FROM scan_discovery_dirs WHERE session_id = ? AND state = 1) + "
    "(SELECT COUNT(*) FROM scan_discovery_files WHERE session_id = ? AND state = 1)"));
  active.bindValue(0, sessionId);
  active.bindValue(1, sessionId);
  if (!active.exec() || !active.next())
  {
    return rollback(database, active, errorMessage);
  }
  if (active.value(0).toLongLong() != 0)
  {
    return rollback(
      database,
      QStringLiteral("Media mode cannot change while durable work is leased."),
      errorMessage);
  }

  if (oldMode != newMode)
  {
    QSqlQuery retireCandidates(database);
    retireCandidates.prepare(QStringLiteral(
      "UPDATE scan_discovery_journal_candidates SET state=3,lease_run_id=0,"
      "lease_token=NULL,error=CASE WHEN error='' THEN ? ELSE error END,updated_ms=? "
      "WHERE session_id=? AND state IN (0,1)"));
    retireCandidates.bindValue(
      0, QStringLiteral("The journal candidate was retired by a media-mode transition."));
    retireCandidates.bindValue(1, nowMs());
    retireCandidates.bindValue(2, sessionId);
    if (!retireCandidates.exec())
    {
      return rollback(database, retireCandidates, errorMessage);
    }
  }

  const bool widening =
    oldMode != newMode
    && (newMode == MediaMode::Both || (oldMode != MediaMode::Both && newMode != MediaMode::Both));
  QSqlQuery mutation(database);
  if (oldMode != newMode)
  {
    mutation.prepare(
      QStringLiteral("DELETE FROM scan_directory_completion_queue WHERE session_id=?"));
    mutation.bindValue(0, sessionId);
    if (!mutation.exec())
    {
      return rollback(database, mutation, errorMessage);
    }
  }
  if (widening)
  {
    mutation.prepare(QStringLiteral("DELETE FROM scan_discovery_files WHERE session_id = ?"));
    mutation.bindValue(0, sessionId);
    if (!mutation.exec())
    {
      return rollback(database, mutation, errorMessage);
    }
    mutation.prepare(
      QStringLiteral("DELETE FROM scan_discovery_file_spool WHERE session_id = ?"));
    mutation.bindValue(0, sessionId);
    if (!mutation.exec())
    {
      return rollback(database, mutation, errorMessage);
    }
    // Widening starts a new discovery generation.  Retire the complete old
    // frontier before seeding its roots; merely resetting the old rows leaves
    // both generations eligible for leasing and replays every path twice.
    // Discovery files/spool rows were removed above, while published files,
    // issue history, scope configuration, and candidate membership remain
    // session-owned state and are intentionally preserved.
    mutation.prepare(QStringLiteral("DELETE FROM scan_discovery_dirs WHERE session_id = ?"));
    mutation.bindValue(0, sessionId);
    if (!mutation.exec())
    {
      return rollback(database, mutation, errorMessage);
    }
    mutation.prepare(QStringLiteral(
      "INSERT OR IGNORE INTO scan_discovery_dirs("
      "session_id, scope_ordinal, generation, relative_path, relative_path_key, volume_key, "
      "directory_file_id, state) "
      "SELECT session_id, ordinal, "
      "(SELECT generation + 1 FROM scan_discovery_sessions WHERE id = ?), "
      "'', X'00', volume_key, root_file_id, 0 FROM scan_discovery_scopes "
      "WHERE session_id = ? AND scope_kind = 0 AND enabled = 1"));
    mutation.bindValue(0, sessionId);
    mutation.bindValue(1, sessionId);
    if (!mutation.exec())
    {
      return rollback(database, mutation, errorMessage);
    }
  }
  else if (oldMode != newMode)
  {
    const int retainedMediaType = newMode == MediaMode::Photos ? static_cast<int>(MediaType::Photo)
                                                               : static_cast<int>(MediaType::Video);
    mutation.prepare(
      QStringLiteral("DELETE FROM scan_discovery_files WHERE session_id = ? AND media_type <> ?"));
    mutation.bindValue(0, sessionId);
    mutation.bindValue(1, retainedMediaType);
    if (!mutation.exec())
    {
      return rollback(database, mutation, errorMessage);
    }
    mutation.prepare(QStringLiteral(
      "DELETE FROM files WHERE discovery_session_id = ? AND media_type <> ?"));
    mutation.bindValue(0, sessionId);
    mutation.bindValue(1, retainedMediaType);
    if (!mutation.exec())
    {
      return rollback(database, mutation, errorMessage);
    }
    mutation.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_file_spool WHERE session_id = ? AND media_type <> ?"));
    mutation.bindValue(0, sessionId);
    mutation.bindValue(1, retainedMediaType);
    if (!mutation.exec())
    {
      return rollback(database, mutation, errorMessage);
    }
    mutation.prepare(QStringLiteral(
      "UPDATE scan_discovery_dirs SET "
      "pending_file_jobs = (SELECT COUNT(*) FROM scan_discovery_files AS f "
      "WHERE f.directory_id = scan_discovery_dirs.id AND f.state IN (0, 1)) + "
      "(SELECT COUNT(*) FROM scan_discovery_file_spool AS spool "
      "WHERE spool.session_id = scan_discovery_dirs.session_id "
      "AND spool.directory_id = scan_discovery_dirs.id) "
      "WHERE session_id = ?"));
    mutation.bindValue(0, sessionId);
    if (!mutation.exec())
    {
      return rollback(database, mutation, errorMessage);
    }
    mutation.prepare(QStringLiteral(
      "INSERT OR IGNORE INTO scan_directory_completion_queue("
      "session_id,directory_id,queued_ms) "
      "SELECT session_id,id,? FROM scan_discovery_dirs "
      "WHERE session_id=? AND state=2 AND pending_file_jobs=0"));
    mutation.bindValue(0, nowMs());
    mutation.bindValue(1, sessionId);
    if (
      !mutation.exec()
      || !drainDirectoryCompletionQueueInTransaction(
            database, sessionId, kDirectoryCompletionBatchSize, errorMessage)
            .has_value())
    {
      if (mutation.lastError().isValid())
      {
        fail(mutation, errorMessage);
      }
      database.rollback();
      return false;
    }
  }

  // A media-mode change changes the candidate contract for every volume in
  // this session.  Existing journal materialization obligations therefore
  // cannot be rebound to the new plan (unlike an unaffected volume during a
  // narrow scope restart); retire them atomically before publishing the new
  // configuration digest/generation.
  if (oldMode != newMode)
  {
    mutation.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_journal_materialization_witness WHERE session_id=?"));
    mutation.bindValue(0, sessionId);
    if (!mutation.exec())
    {
      return rollback(database, mutation, errorMessage);
    }
  }

  session.prepare(QStringLiteral(
    "UPDATE scan_discovery_sessions SET configuration_digest = ?, media_mode = ?, "
    "generation = generation + CASE WHEN ? THEN 1 ELSE 0 END, "
    "state = CASE WHEN ? THEN 0 ELSE state END, "
    "coverage_state = CASE WHEN ? THEN 0 ELSE coverage_state END, "
    "completed_ms = CASE WHEN ? THEN NULL ELSE completed_ms END, updated_ms = ? "
    "WHERE id = ?"));
  session.bindValue(0, newConfigurationDigest);
  session.bindValue(1, newModeValue);
  session.bindValue(2, widening ? 1 : 0);
  session.bindValue(3, widening ? 1 : 0);
  session.bindValue(4, widening ? 1 : 0);
  session.bindValue(5, widening ? 1 : 0);
  session.bindValue(6, nowMs());
  session.bindValue(7, sessionId);
  if (!session.exec() || session.numRowsAffected() != 1)
  {
    return rollback(database, session, errorMessage);
  }
  if (oldMode != newMode)
  {
    if (widening)
    {
      // The generation bump above makes every retained membership row belong
      // to the retired plan.  The new traversal therefore starts with an
      // empty, authoritative current-generation ledger; its registrations
      // promote only keys actually observed under the new media contract.
      // Keeping this count valid is safe because the current generation has
      // no rows yet, while leaving it invalid would make the exact closure
      // fence reject a fully drained widened traversal forever.
      QSqlQuery resetPlan(database);
      if (!resetPlan.prepare(QStringLiteral(
            "UPDATE scan_discovery_sessions SET candidate_plan_state=0, "
            "candidate_count_valid=1, discovered_candidates=0, "
            "unique_checked_count=0, unique_checked_count_valid=1, updated_ms=? "
            "WHERE id=? AND state<>6")))
      {
        database.rollback();
        return fail(resetPlan, errorMessage);
      }
      resetPlan.bindValue(0, nowMs());
      resetPlan.bindValue(1, sessionId);
      if (!resetPlan.exec() || resetPlan.numRowsAffected() != 1)
      {
        database.rollback();
        return fail(
          resetPlan.lastError().text().isEmpty()
            ? QStringLiteral("The widened discovery candidate plan could not be reset.")
            : resetPlan.lastError().text(),
          errorMessage);
      }
    }
    else if (!invalidateDiscoveryCandidatePlanInTransaction(database, sessionId, errorMessage))
    {
      database.rollback();
      return false;
    }
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::deferVolume(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& volumeKey,
  const QString& reason,
  const qint64 metadataP95Ms,
  const double metadataThroughputPerSecond,
  QString* errorMessage)
{
  const QString durableReason = reason.trimmed().left(2048);
  if (
    sessionId <= 0 || volumeKey.isEmpty() || durableReason.isEmpty() || metadataP95Ms < 0
    || !std::isfinite(metadataThroughputPerSecond) || metadataThroughputPerSecond < 0.0)
  {
    return fail(QStringLiteral("The slow-volume deferral request is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  QSqlQuery volume(database);
  volume.prepare(QStringLiteral(
    "SELECT 1 FROM scan_discovery_volumes WHERE session_id = ? AND volume_key = ?"));
  volume.bindValue(0, sessionId);
  volume.bindValue(1, volumeKey);
  if (!volume.exec() || !volume.next())
  {
    return rollback(
      database,
      volume.lastError().text().isEmpty()
        ? QStringLiteral("The volume does not belong to the durable scan session.")
        : volume.lastError().text(),
      errorMessage);
  }

  const qint64 timestamp = nowMs();
  QSqlQuery defer(database);
  defer.prepare(QStringLiteral(
    "INSERT INTO scan_discovery_volume_deferrals("
    "session_id,volume_key,reason,is_deferred,deferred_ms,updated_ms,"
    "metadata_p95_ms,metadata_throughput_per_sec,retry_count) "
    "VALUES(?,?,?,1,?,?,?,?,0) "
    "ON CONFLICT(session_id,volume_key) DO UPDATE SET "
    "reason=excluded.reason,is_deferred=1,"
    "deferred_ms=CASE WHEN scan_discovery_volume_deferrals.is_deferred=1 "
    "THEN scan_discovery_volume_deferrals.deferred_ms ELSE excluded.deferred_ms END,"
    "updated_ms=excluded.updated_ms,metadata_p95_ms=excluded.metadata_p95_ms,"
    "metadata_throughput_per_sec=excluded.metadata_throughput_per_sec"));
  defer.bindValue(0, sessionId);
  defer.bindValue(1, volumeKey);
  defer.bindValue(2, durableReason);
  defer.bindValue(3, timestamp);
  defer.bindValue(4, timestamp);
  defer.bindValue(5, metadataP95Ms);
  defer.bindValue(6, metadataThroughputPerSecond);
  if (!defer.exec())
  {
    return rollback(database, defer, errorMessage);
  }

  QSqlQuery session(database);
  session.prepare(QStringLiteral(
    "UPDATE scan_discovery_sessions SET coverage_state=0,completed_ms=NULL,"
    "candidate_plan_state=2,updated_ms=? WHERE id=?"));
  session.bindValue(0, timestamp);
  session.bindValue(1, sessionId);
  if (!session.exec() || session.numRowsAffected() != 1)
  {
    return rollback(database, session, errorMessage);
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::retryDeferredVolume(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& volumeKey,
  QString* errorMessage)
{
  if (sessionId <= 0 || volumeKey.isEmpty())
  {
    return fail(QStringLiteral("The slow-volume retry request is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  QSqlQuery retry(database);
  retry.prepare(QStringLiteral(
    "UPDATE scan_discovery_volume_deferrals SET is_deferred=0,updated_ms=?,"
    "retry_count=retry_count+1 WHERE session_id=? AND volume_key=? AND is_deferred=1"));
  retry.bindValue(0, nowMs());
  retry.bindValue(1, sessionId);
  retry.bindValue(2, volumeKey);
  if (!retry.exec() || retry.numRowsAffected() != 1)
  {
    return rollback(
      database,
      retry.lastError().text().isEmpty() ? QStringLiteral("The volume is not deferred.")
                                         : retry.lastError().text(),
      errorMessage);
  }
  QSqlQuery plan(database);
  plan.prepare(QStringLiteral(
    "UPDATE scan_discovery_sessions SET candidate_plan_state=0,updated_ms=? "
    "WHERE id=? AND state<>6 AND candidate_count_valid=1"));
  plan.bindValue(0, nowMs());
  plan.bindValue(1, sessionId);
  if (!plan.exec())
  {
    return rollback(database, plan, errorMessage);
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::returnLeasedFileJobsForVolume(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& volumeKey,
  QString* errorMessage)
{
  if (sessionId <= 0 || volumeKey.isEmpty())
  {
    return fail(QStringLiteral("The durable volume identity is invalid."), errorMessage);
  }
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  QSqlQuery reset(database);
  reset.prepare(QStringLiteral(
    "UPDATE scan_discovery_files SET state=0,retry_count=retry_count+1,updated_ms=? "
    "WHERE session_id=? AND state=1 AND directory_id IN("
    "SELECT id FROM scan_discovery_dirs WHERE session_id=? AND volume_key=?)"));
  reset.bindValue(0, nowMs());
  reset.bindValue(1, sessionId);
  reset.bindValue(2, sessionId);
  reset.bindValue(3, volumeKey);
  if (!reset.exec())
  {
    return rollback(database, reset, errorMessage);
  }
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

QVector<DiscoveryVolumeDeferral> DurableScanState::deferredVolumes(
  const QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  QVector<DiscoveryVolumeDeferral> result;
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The durable scan session is invalid."), errorMessage);
    return result;
  }
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "SELECT volume_key,reason,deferred_ms,updated_ms,metadata_p95_ms,"
    "metadata_throughput_per_sec,retry_count "
    "FROM scan_discovery_volume_deferrals "
    "WHERE session_id=? AND is_deferred=1 ORDER BY updated_ms DESC,volume_key"));
  query.bindValue(0, sessionId);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return result;
  }
  while (query.next())
  {
    result.push_back(DiscoveryVolumeDeferral{
      .sessionId = sessionId,
      .volumeKey = query.value(0).toByteArray(),
      .reason = query.value(1).toString(),
      .deferredMs = query.value(2).toLongLong(),
      .updatedMs = query.value(3).toLongLong(),
      .metadataP95Ms = query.value(4).toLongLong(),
      .metadataThroughputPerSecond = query.value(5).toDouble(),
      .retryCount = query.value(6).toInt(),
    });
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return {};
  }
  return result;
}

std::optional<bool> DurableScanState::isVolumeDeferred(
  const QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& volumeKey,
  QString* errorMessage)
{
  if (sessionId <= 0 || volumeKey.isEmpty())
  {
    fail(QStringLiteral("The durable volume identity is invalid."), errorMessage);
    return std::nullopt;
  }
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "SELECT is_deferred FROM scan_discovery_volume_deferrals "
    "WHERE session_id=? AND volume_key=?"));
  query.bindValue(0, sessionId);
  query.bindValue(1, volumeKey);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  if (!query.next())
  {
    return false;
  }
  return query.value(0).toBool();
}

DiscoveryProgress DurableScanState::progress(
  const QSqlDatabase& database,
  const qint64 sessionId,
  QString* errorMessage,
  const QStringList& configuredEnabledExclusions)
{
  constexpr int kMaximumProgressEntries = 256;
  DiscoveryProgress result;
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "SELECT "
    "SUM(CASE WHEN directory.state=3 AND directory.error='' THEN 1 ELSE 0 END),"
    "SUM(CASE WHEN directory.state<>3 AND deferred.volume_key IS NULL THEN 1 ELSE 0 END),"
    "SUM(CASE WHEN directory.state=3 AND directory.error<>'' THEN 1 ELSE 0 END),"
    "SUM(CASE WHEN directory.state<>3 AND deferred.volume_key IS NOT NULL THEN 1 ELSE 0 END),"
    "COALESCE(SUM(CASE WHEN deferred.volume_key IS NULL "
    "THEN directory.pending_file_jobs ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN deferred.volume_key IS NOT NULL "
    "THEN directory.pending_file_jobs ELSE 0 END),0) "
    "FROM scan_discovery_dirs AS directory "
    "LEFT JOIN scan_discovery_volume_deferrals AS deferred "
    "ON deferred.session_id=directory.session_id "
    "AND deferred.volume_key=directory.volume_key AND deferred.is_deferred=1 "
    "WHERE directory.session_id=?"));
  query.bindValue(0, sessionId);
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return result;
  }
  result.directoriesCompleted = query.value(0).toLongLong();
  result.directoriesPending = query.value(1).toLongLong();
  result.directoriesRejected = query.value(2).toLongLong();
  result.directoriesDeferred = query.value(3).toLongLong();
  result.filesPending = query.value(4).toLongLong();
  result.filesDeferred = query.value(5).toLongLong();
  query.prepare(QStringLiteral(
    "SELECT "
    "COALESCE(SUM(CASE WHEN state IN (2, 3) THEN 1 ELSE 0 END), 0) "
    "FROM scan_discovery_files WHERE session_id = ?"));
  query.bindValue(0, sessionId);
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return result;
  }
  result.filesProcessed = query.value(0).toLongLong();
  query.prepare(QStringLiteral(
    "SELECT "
    "SUM(CASE WHEN queue.state IN (1,2) THEN 1 ELSE 0 END),"
    "SUM(CASE WHEN queue.state=0 AND deferred.volume_key IS NULL THEN 1 ELSE 0 END),"
    "SUM(CASE WHEN queue.state=0 AND deferred.volume_key IS NOT NULL THEN 1 ELSE 0 END) "
    "FROM scan_change_queue AS queue "
    "LEFT JOIN scan_discovery_volume_deferrals AS deferred "
    "ON deferred.session_id=queue.session_id AND deferred.volume_key=queue.volume_key "
    "AND deferred.is_deferred=1 WHERE queue.session_id=?"));
  query.bindValue(0, sessionId);
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return result;
  }
  result.changedFilesProcessed = query.value(0).toLongLong();
  result.changedFilesPending = query.value(1).toLongLong();
  result.changedFilesDeferred = query.value(2).toLongLong();
  query.prepare(QStringLiteral(
    "SELECT coverage_state,discovered_candidates,candidate_plan_state,candidate_count_valid,"
    "unique_checked_count,unique_checked_count_valid "
    "FROM scan_discovery_sessions WHERE id = ?"));
  query.bindValue(0, sessionId);
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return result;
  }
  result.coverage = static_cast<DiscoveryCoverageState>(query.value(0).toInt());
  result.discoveredCandidates = qMax<qint64>(0, query.value(1).toLongLong());
  result.candidatePlanState = static_cast<DiscoveryCandidatePlanState>(
    qBound(0, query.value(2).toInt(), 2));
  result.candidateCountValid = query.value(3).toBool();
  result.discoveredCandidatesExact =
    result.candidateCountValid
    && result.candidatePlanState == DiscoveryCandidatePlanState::Closed;
  result.uniqueCheckedCount = qMax<qint64>(0, query.value(4).toLongLong());
  result.uniqueCheckedCountValid = query.value(5).toBool();

  // These aggregates return at most one row per configured scope/volume. They
  // are backed by covering frontier/change indexes and never materialize file
  // rows into application memory, even for indexes containing millions of
  // files.
  query.prepare(QStringLiteral(
    "SELECT s.ordinal, s.locator, s.volume_key, s.enabled, "
    "v.journal_supported, v.state, "
    "COALESCE(SUM(CASE WHEN d.state = 3 AND d.error = '' THEN 1 ELSE 0 END), 0), "
    "COALESCE(SUM(CASE WHEN d.id IS NOT NULL AND d.state<>3 "
    "AND deferred.volume_key IS NULL THEN 1 ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN d.state = 3 AND d.error <> '' THEN 1 ELSE 0 END), 0), "
    "COALESCE(SUM(CASE WHEN d.id IS NOT NULL AND d.state<>3 "
    "AND deferred.volume_key IS NOT NULL THEN 1 ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN deferred.volume_key IS NULL THEN d.pending_file_jobs ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN deferred.volume_key IS NOT NULL THEN d.pending_file_jobs ELSE 0 END),0),"
    "CASE WHEN deferred.is_deferred=1 THEN 1 ELSE 0 END, "
    "COALESCE(deferred.reason,'') "
    "FROM scan_discovery_scopes AS s "
    "LEFT JOIN scan_discovery_volumes AS v "
    "ON v.session_id = s.session_id AND v.volume_key = s.volume_key "
    "LEFT JOIN scan_discovery_dirs AS d "
    "ON d.session_id = s.session_id AND d.scope_ordinal = s.ordinal "
    "LEFT JOIN scan_discovery_volume_deferrals AS deferred "
    "ON deferred.session_id=s.session_id AND deferred.volume_key=s.volume_key "
    "AND deferred.is_deferred=1 "
    "WHERE s.session_id = ? AND s.scope_kind = 0 "
    "GROUP BY s.ordinal, s.locator, s.volume_key, s.enabled, "
    "v.journal_supported, v.state, deferred.is_deferred, deferred.reason "
    "ORDER BY s.ordinal LIMIT ?"));
  query.bindValue(0, sessionId);
  query.bindValue(1, kMaximumProgressEntries);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return result;
  }
  while (query.next())
  {
    result.scopes.push_back(DiscoveryProgress::Scope{
      .ordinal = query.value(0).toInt(),
      .locator = query.value(1).toString(),
      .volumeKey = query.value(2).toByteArray(),
      .enabled = query.value(3).toBool(),
      .journalSupported = query.value(4).toBool(),
      .volumeState = query.value(5).toInt(),
      .directoriesCompleted = query.value(6).toLongLong(),
      .directoriesPending = query.value(7).toLongLong(),
      .directoriesRejected = query.value(8).toLongLong(),
      .directoriesDeferred = query.value(9).toLongLong(),
      .filesPending = query.value(10).toLongLong(),
      .filesDeferred = query.value(11).toLongLong(),
      .volumeDeferred = query.value(12).toBool(),
      .deferralReason = query.value(13).toString(),
    });
  }

  QStringList enabledExclusions;
  QSet<QString> enabledExclusionKeys;
  const auto appendEnabledExclusions = [&](QSqlQuery& exclusions) {
    while (exclusions.next())
    {
      const QString normalized = normalizePathForCompare(exclusions.value(0).toString());
      if (!normalized.isEmpty() && !enabledExclusionKeys.contains(normalized))
      {
        enabledExclusionKeys.insert(normalized);
        enabledExclusions.push_back(normalized);
      }
    }
    return !exclusions.lastError().isValid();
  };
  QSqlQuery durableExclusions(database);
  durableExclusions.prepare(QStringLiteral(
    "SELECT locator FROM scan_discovery_scopes "
    "WHERE session_id = ? AND scope_kind = 1 AND enabled = 1"));
  durableExclusions.bindValue(0, sessionId);
  if (!durableExclusions.exec() || !appendEnabledExclusions(durableExclusions))
  {
    fail(durableExclusions, errorMessage);
    return result;
  }
  for (const QString& locator : configuredEnabledExclusions)
  {
    const QString normalized = normalizePathForCompare(locator);
    if (!normalized.isEmpty() && !enabledExclusionKeys.contains(normalized))
    {
      enabledExclusionKeys.insert(normalized);
      enabledExclusions.push_back(normalized);
    }
  }

  QStringList activeIssueClauses;
  activeIssueClauses.reserve(enabledExclusions.size());
  for ([[maybe_unused]] const QString& exclusion : std::as_const(enabledExclusions))
  {
    activeIssueClauses.push_back(QStringLiteral(
      "(replace(issue.directory_locator, '\\', '/') = ? COLLATE NOCASE OR "
      "replace(issue.directory_locator, '\\', '/') LIKE ? ESCAPE '!' COLLATE NOCASE)"));
  }
  QString activeIssueSql = QStringLiteral(
    "SELECT issue.scope_ordinal, scope.volume_key, COUNT(*) "
    "FROM scan_directory_issues AS issue "
    "JOIN scan_discovery_scopes AS scope "
    "ON scope.session_id = issue.session_id AND scope.scope_kind = 0 "
    "AND scope.ordinal = issue.scope_ordinal "
    "WHERE issue.session_id = ? AND issue.resolution = 0");
  if (!activeIssueClauses.isEmpty())
  {
    activeIssueSql +=
      QStringLiteral(" AND NOT (%1)").arg(activeIssueClauses.join(QStringLiteral(" OR ")));
  }
  activeIssueSql += QStringLiteral(" GROUP BY issue.scope_ordinal, scope.volume_key");
  QSqlQuery activeIssues(database);
  if (!activeIssues.prepare(activeIssueSql))
  {
    fail(activeIssues, errorMessage);
    return result;
  }
  int activeIssueBindIndex = 0;
  activeIssues.bindValue(activeIssueBindIndex++, sessionId);
  for (const QString& exclusion : std::as_const(enabledExclusions))
  {
    activeIssues.bindValue(activeIssueBindIndex++, exclusion);
    activeIssues.bindValue(
      activeIssueBindIndex++, escapeSqlLikeWithBang(exclusion) + QStringLiteral("/%"));
  }
  if (!activeIssues.exec())
  {
    fail(activeIssues, errorMessage);
    return result;
  }
  result.activeIssues = 0;
  QHash<QByteArray, qint64> activeIssuesByVolume;
  while (activeIssues.next())
  {
    const int scopeOrdinal = activeIssues.value(0).toInt();
    const QByteArray volumeKey = activeIssues.value(1).toByteArray();
    const qint64 count = activeIssues.value(2).toLongLong();
    bool scopeEnabled = false;
    for (DiscoveryProgress::Scope& scope : result.scopes)
    {
      if (scope.ordinal == scopeOrdinal)
      {
        scopeEnabled = scope.enabled;
        if (scopeEnabled)
        {
          scope.activeIssues = count;
        }
        break;
      }
    }
    if (scopeEnabled)
    {
      const qint64 previousVolumeCount = activeIssuesByVolume.value(volumeKey);
      activeIssuesByVolume[volumeKey] =
        count > std::numeric_limits<qint64>::max() - previousVolumeCount
          ? std::numeric_limits<qint64>::max()
          : previousVolumeCount + qMax<qint64>(0, count);
      result.activeIssues =
        count > std::numeric_limits<qint64>::max() - result.activeIssues
          ? std::numeric_limits<qint64>::max()
          : result.activeIssues + qMax<qint64>(0, count);
    }
  }
  if (activeIssues.lastError().isValid())
  {
    result.activeIssues = -1;
    fail(activeIssues, errorMessage);
    return result;
  }

  query.prepare(QStringLiteral(
    "SELECT v.volume_key, "
    "COALESCE((SELECT MIN(s.locator) FROM scan_discovery_scopes AS s "
    "WHERE s.session_id = v.session_id AND s.volume_key = v.volume_key "
    "AND s.scope_kind = 0 AND s.enabled = 1), ''), "
    "(SELECT COUNT(*) FROM scan_discovery_scopes AS s "
    "WHERE s.session_id = v.session_id AND s.volume_key = v.volume_key "
    "AND s.scope_kind = 0 AND s.enabled = 1), "
    "v.journal_supported, v.state, v.cursor_usn, v.fence_usn, "
    "CASE WHEN deferred.is_deferred=1 THEN 1 ELSE 0 END, "
    "COALESCE(deferred.reason,''), COALESCE(deferred.deferred_ms,0), "
    "COALESCE(deferred.metadata_p95_ms,0), "
    "COALESCE(deferred.metadata_throughput_per_sec,0.0), "
    "COALESCE(deferred.retry_count,0) "
    "FROM scan_discovery_volumes AS v "
    "LEFT JOIN scan_discovery_volume_deferrals AS deferred "
    "ON deferred.session_id=v.session_id AND deferred.volume_key=v.volume_key "
    "AND deferred.is_deferred=1 WHERE v.session_id = ? "
    "ORDER BY v.volume_key LIMIT ?"));
  query.bindValue(0, sessionId);
  query.bindValue(1, kMaximumProgressEntries);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return result;
  }
  QHash<QByteArray, qsizetype> volumeIndexes;
  while (query.next())
  {
    const QByteArray volumeKey = query.value(0).toByteArray();
    volumeIndexes.insert(volumeKey, result.volumes.size());
    result.volumes.push_back(DiscoveryProgress::Volume{
      .volumeKey = volumeKey,
      .sampleLocator = query.value(1).toString(),
      .includedScopeCount = query.value(2).toInt(),
      .journalSupported = query.value(3).toBool(),
      .state = query.value(4).toInt(),
      .cursorUsn = query.value(5).toLongLong(),
      .fenceUsn = query.value(6).toLongLong(),
      .activeIssues = activeIssuesByVolume.value(volumeKey),
      .deferred = query.value(7).toBool(),
      .deferralReason = query.value(8).toString(),
      .deferredMs = query.value(9).toLongLong(),
      .metadataP95Ms = query.value(10).toLongLong(),
      .metadataThroughputPerSecond = query.value(11).toDouble(),
      .deferralRetryCount = query.value(12).toInt(),
    });
  }

  query.prepare(QStringLiteral(
    "SELECT volume_key, "
    "SUM(CASE WHEN state = 3 AND error = '' THEN 1 ELSE 0 END), "
    "SUM(CASE WHEN state <> 3 THEN 1 ELSE 0 END), "
    "SUM(CASE WHEN state = 3 AND error <> '' THEN 1 ELSE 0 END), "
    "COALESCE(SUM(pending_file_jobs),0) "
    "FROM scan_discovery_dirs WHERE session_id = ? GROUP BY volume_key"));
  query.bindValue(0, sessionId);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return result;
  }
  while (query.next())
  {
    const auto found = volumeIndexes.constFind(query.value(0).toByteArray());
    if (found == volumeIndexes.cend())
    {
      continue;
    }
    auto& volume = result.volumes[*found];
    volume.directoriesCompleted = query.value(1).toLongLong();
    volume.directoriesRejected = query.value(3).toLongLong();
    if (volume.deferred)
    {
      volume.directoriesDeferred = query.value(2).toLongLong();
      volume.filesDeferred = query.value(4).toLongLong();
    }
    else
    {
      volume.directoriesPending = query.value(2).toLongLong();
      volume.filesPending = query.value(4).toLongLong();
    }
  }

  query.prepare(QStringLiteral(
    "SELECT volume_key, "
    "SUM(CASE WHEN state IN (1, 2) THEN 1 ELSE 0 END), "
    "SUM(CASE WHEN state = 0 THEN 1 ELSE 0 END) "
    "FROM scan_change_queue WHERE session_id = ? GROUP BY volume_key"));
  query.bindValue(0, sessionId);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return result;
  }
  while (query.next())
  {
    const auto found = volumeIndexes.constFind(query.value(0).toByteArray());
    if (found == volumeIndexes.cend())
    {
      continue;
    }
    auto& volume = result.volumes[*found];
    volume.changesProcessed = query.value(1).toLongLong();
    if (volume.deferred)
    {
      volume.changesDeferred = query.value(2).toLongLong();
    }
    else
    {
      volume.changesPending = query.value(2).toLongLong();
    }
  }
  return result;
}

bool DurableScanState::setSessionState(
  QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoverySessionState state,
  QString* errorMessage)
{
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "UPDATE scan_discovery_sessions SET state = ?, updated_ms = ?, "
    "coverage_state = CASE WHEN ? = 5 THEN coverage_state ELSE 0 END "
    "WHERE id = ? AND state <> 6"));
  query.bindValue(0, static_cast<int>(state));
  query.bindValue(1, nowMs());
  query.bindValue(2, static_cast<int>(state));
  query.bindValue(3, sessionId);
  if (!query.exec() || query.numRowsAffected() != 1)
  {
    return fail(
      query.lastError().text().isEmpty() ? QStringLiteral("Discovery session was not found.")
                                         : query.lastError().text(),
      errorMessage);
  }
  return true;
}

}  // namespace dedup
