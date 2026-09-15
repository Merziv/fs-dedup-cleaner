#include "DurableScanState.h"
#include "DurableScanStateInternal.h"
#include "PathUtils.h"

#include <QtCore/QByteArrayView>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QLoggingCategory>
#include <QtCore/QSet>
#include <QtCore/QVariant>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

Q_LOGGING_CATEGORY(durableScanStateLog, "fsdedup.scan")

namespace dedup {
using namespace durable_scan_internal;

namespace {

// A non-journal volume in state=1 is normally an abandoned consistency pass
// and must be rebuilt from its authorized roots.  A deliberate idle location
// restart also leaves that marker behind, however, after atomically replacing
// the selected scope with a clean pending root.  Keep recovery fail-closed by
// classifying a volume as interrupted only when its durable frontier proves
// that work was admitted, or when the expected clean frontier is incomplete.
//
// This is deliberately evaluated once before recovery mutations. The
// aliases are supplied only by this file's
// fixed query strings; they are not user-controlled SQL.  A fresh pending
// root is exempt only when *all* enabled included scopes on the volume have
// the exact current-generation root identity.  Any lease, child, file/spool
// row, admission count, stale-generation row, malformed root, or missing root
// keeps the historical crash-recovery/rebase behavior.
QString interruptedNonJournalVolumePredicate(
  const QString& sessionAlias, const QString& volumeAlias)
{
  return QStringLiteral(
           "("
           "typeof(%2.volume_key)<>'blob' OR length(%2.volume_key)<>8 OR "
           "typeof(%2.volume_serial)<>'blob' OR length(%2.volume_serial)<>8 OR "
           // No enabled included scope on the volume is itself an invalid
           // durable plan; keep recovery fail-closed for that corruption.
           "NOT EXISTS(SELECT 1 FROM scan_discovery_scopes AS expected "
           "WHERE expected.session_id=%1.id AND expected.scope_kind=0 "
           "AND expected.enabled=1 AND expected.volume_key=%2.volume_key) "
           "OR EXISTS(SELECT 1 FROM scan_discovery_scopes AS expected "
           "WHERE expected.session_id=%1.id AND expected.scope_kind=0 "
           "AND expected.enabled=1 AND expected.volume_key=%2.volume_key "
           "AND NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS root "
           "WHERE root.session_id=expected.session_id "
           "AND root.scope_ordinal=expected.ordinal "
           "AND root.generation=%1.generation "
           "AND root.relative_path='' AND root.relative_path_key=X'00' "
           "AND root.volume_key=expected.volume_key "
           "AND typeof(root.volume_key)='blob' AND length(root.volume_key)=8 "
           "AND typeof(expected.root_volume_serial)='blob' AND length(expected.root_volume_serial)=8 "
           "AND typeof(expected.root_file_id)='blob' AND length(expected.root_file_id)=16 "
           "AND expected.root_volume_serial=%2.volume_serial "
           "AND root.directory_file_id=expected.root_file_id "
           "AND typeof(root.directory_file_id)='blob' "
           "AND length(root.directory_file_id)=16 "
           "AND root.state=0 AND root.parent_directory_id IS NULL "
           "AND root.pending_file_jobs=0 AND root.retry_count=0 "
           "AND root.lease_token IS NULL AND root.error='')) "
           // Any row that is not one of the authorized clean roots, including
           // an unexpected/disabled-scope row or a root with the wrong file
           // identity, proves that a traversal crossed the boundary.  Keep
           // this matching the root proof above rather than relying only on
           // relative_path_key=00.
           "OR EXISTS(SELECT 1 FROM scan_discovery_dirs AS work "
           "WHERE work.session_id=%1.id AND work.volume_key=%2.volume_key "
           "AND NOT EXISTS(SELECT 1 FROM scan_discovery_scopes AS expected "
           "WHERE expected.session_id=work.session_id AND expected.scope_kind=0 "
           "AND expected.enabled=1 AND expected.ordinal=work.scope_ordinal "
           "AND expected.volume_key=work.volume_key "
           "AND typeof(expected.volume_key)='blob' AND length(expected.volume_key)=8 "
           "AND expected.root_volume_serial=%2.volume_serial "
           "AND typeof(expected.root_volume_serial)='blob' "
           "AND length(expected.root_volume_serial)=8 "
           "AND expected.root_file_id=work.directory_file_id "
           "AND typeof(expected.root_file_id)='blob' "
           "AND length(expected.root_file_id)=16 "
           "AND work.generation=%1.generation AND work.relative_path='' "
           "AND work.relative_path_key=X'00' AND work.state=0 "
           "AND work.parent_directory_id IS NULL AND work.pending_file_jobs=0 "
           "AND work.retry_count=0 AND work.lease_token IS NULL "
           "AND work.error='')) "
           "OR EXISTS(SELECT 1 "
           "FROM scan_discovery_dirs AS parent INDEXED BY idx_scan_discovery_dirs_volume "
           "CROSS JOIN scan_discovery_files AS file INDEXED BY idx_scan_discovery_files_directory "
           "WHERE parent.session_id=%1.id AND parent.volume_key=%2.volume_key "
           "AND file.directory_id=parent.id AND file.session_id=%1.id) "
           "OR EXISTS(SELECT 1 "
           "FROM scan_discovery_dirs AS parent INDEXED BY idx_scan_discovery_dirs_volume "
           "CROSS JOIN scan_discovery_file_spool AS spool "
           "WHERE parent.session_id=%1.id AND parent.volume_key=%2.volume_key "
           "AND spool.session_id=%1.id AND spool.directory_id=parent.id) "
           // Admission counters are monotonic fairness history, not lease
           // ownership. A positive value is conservative evidence that this
           // state=1 fallback volume admitted work in the old generation;
           // recovery resets the affected volume's history after rebuilding
           // its frontier. It must not be used as a retirement blocker.
           "OR EXISTS(SELECT 1 FROM scan_discovery_volume_admission AS admission "
           "WHERE admission.session_id=%1.id AND admission.volume_key=%2.volume_key "
           "AND(admission.directory_lease_count>0 OR admission.file_lease_count>0))"
           ")")
    .arg(sessionAlias, volumeAlias);
}

QString compactDiscoveryRelativePath(QStringView directoryPath, QStringView leafName)
{
  QString directory = QDir::fromNativeSeparators(directoryPath.toString());
  while (directory.startsWith(QLatin1Char('/')))
  {
    directory.remove(0, 1);
  }
  if (directory.isEmpty())
  {
    return leafName.toString();
  }
  if (directory.endsWith(QLatin1Char('/')))
  {
    directory.chop(1);
  }
  return directory + QLatin1Char('/') + leafName.toString();
}

bool decodeBinaryPathKey(const QByteArray& pathKey, int* kindOut, QString* lexicalOut)
{
  if (
    pathKey.size() < 6 || (pathKey.size() % 2) != 0 || pathKey[0] != 'W' || pathKey[1] != 'L'
    || static_cast<unsigned char>(pathKey[2]) != 1U)
  {
    return false;
  }
  const int kind = static_cast<unsigned char>(pathKey[3]);
  const qsizetype charCount = (pathKey.size() - 4) / 2;
  QString lexical(charCount, Qt::Uninitialized);
  for (qsizetype index = 0; index < charCount; ++index)
  {
    const ushort lo = static_cast<unsigned char>(pathKey[4 + index * 2]);
    const ushort hi = static_cast<unsigned char>(pathKey[4 + index * 2 + 1]);
    lexical[index] = QChar(static_cast<ushort>(lo | (hi << 8U)));
  }
  if (kindOut != nullptr)
  {
    *kindOut = kind;
  }
  if (lexicalOut != nullptr)
  {
    *lexicalOut = std::move(lexical);
  }
  return true;
}

std::optional<qint64> ensureMembershipPrefixId(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QString& dirKey,
  MembershipPrefixCache& cache,
  QString* errorMessage)
{
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The membership prefix session is invalid."), errorMessage);
    return std::nullopt;
  }
  cache.resetForSession(sessionId);
  const QString safeDirKey = nonNullMembershipText(dirKey);
  if (cache.lastPrefixId > 0 && cache.lastDirKey == safeDirKey)
  {
    return cache.lastPrefixId;
  }
  const qint64 cached = cache.ids.value(safeDirKey, -1);
  if (cached > 0)
  {
    cache.lastDirKey = safeDirKey;
    cache.lastPrefixId = cached;
    return cached;
  }

  QSqlQuery insert(database);
  if (!insert.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO scan_discovery_membership_prefixes(session_id,dir_key) "
        "VALUES(?,?)")))
  {
    fail(insert, errorMessage);
    return std::nullopt;
  }
  insert.bindValue(0, sessionId);
  insert.bindValue(1, safeDirKey);
  if (!insert.exec())
  {
    fail(insert, errorMessage);
    return std::nullopt;
  }
  insert.finish();

  QSqlQuery select(database);
  if (!select.prepare(QStringLiteral(
        "SELECT id FROM scan_discovery_membership_prefixes WHERE session_id=? AND dir_key=?")))
  {
    fail(select, errorMessage);
    return std::nullopt;
  }
  select.bindValue(0, sessionId);
  select.bindValue(1, safeDirKey);
  if (!select.exec() || !select.next())
  {
    fail(
      select.lastError().text().isEmpty()
        ? QStringLiteral("The membership prefix row could not be loaded.")
        : select.lastError().text(),
      errorMessage);
    return std::nullopt;
  }
  const qint64 prefixId = select.value(0).toLongLong();
  if (prefixId <= 0)
  {
    fail(QStringLiteral("The membership prefix identifier is invalid."), errorMessage);
    return std::nullopt;
  }
  cache.ids.insert(safeDirKey, prefixId);
  cache.lastDirKey = safeDirKey;
  cache.lastPrefixId = prefixId;
  return prefixId;
}

bool prepareDirectoryCompletionScratch(QSqlDatabase& database, QString* errorMessage)
{
  QSqlQuery query(database);
  const QStringList statements{
    QStringLiteral(
      "CREATE TEMP TABLE IF NOT EXISTS dedup_directory_completion_page("
      "directory_id INTEGER PRIMARY KEY, parent_directory_id INTEGER) WITHOUT ROWID"),
    QStringLiteral(
      "CREATE TEMP TABLE IF NOT EXISTS dedup_completed_directories("
      "directory_id INTEGER PRIMARY KEY, parent_directory_id INTEGER) WITHOUT ROWID"),
  };
  for (const QString& statement : statements)
  {
    if (!query.exec(statement))
    {
      return fail(query, errorMessage);
    }
  }
  if (
    !query.exec(QStringLiteral("DELETE FROM temp.dedup_directory_completion_page"))
    || !query.exec(QStringLiteral("DELETE FROM temp.dedup_completed_directories")))
  {
    return fail(query, errorMessage);
  }
  return true;
}

bool updateCandidatePlanAfterPathDelta(
  QSqlDatabase& database,
  const qint64 sessionId,
  const qint64 added,
  const qint64 removed,
  QString* errorMessage)
{
  if (added == 0 && removed == 0)
  {
    return true;
  }
  QSqlQuery update(database);
  if (!update.prepare(QStringLiteral(
        "UPDATE scan_discovery_sessions SET "
        "discovered_candidates = CASE "
        "WHEN ? > 0 AND discovered_candidates > 9223372036854775807 - ? "
        "THEN 9223372036854775807 "
        "WHEN ? > 0 THEN discovered_candidates + ? "
        "WHEN ? > discovered_candidates THEN 0 "
        "ELSE discovered_candidates - ? END, "
        "candidate_plan_state = 0, updated_ms=? WHERE id=? AND state<>6")))
  {
    return fail(update, errorMessage);
  }
  // Bind both the branch selectors and the arithmetic operands explicitly;
  // using a single signed delta would make qint64 underflow possible when a
  // stale journal tombstone is replayed.
  update.bindValue(0, added);
  update.bindValue(1, added);
  update.bindValue(2, added);
  update.bindValue(3, added);
  update.bindValue(4, removed);
  update.bindValue(5, removed);
  update.bindValue(6, nowMs());
  update.bindValue(7, sessionId);
  if (!update.exec() || update.numRowsAffected() != 1)
  {
    return fail(
      update.lastError().text().isEmpty()
        ? QStringLiteral("The discovery candidate session disappeared while applying a path delta.")
        : update.lastError().text(),
      errorMessage);
  }
  return true;
}

bool removeDiscoveryCandidatePathKeysInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<QByteArray>& pathKeys,
  qint64* removedCount,
  QString* errorMessage)
{
  if (removedCount != nullptr)
  {
    *removedCount = 0;
  }
  if (sessionId <= 0)
  {
    return fail(QStringLiteral("The discovery candidate session is invalid."), errorMessage);
  }
  if (pathKeys.size() > kMaximumCandidateMembershipCheckKeys)
  {
    return fail(QStringLiteral("The candidate membership removal page is too large."), errorMessage);
  }
  // Candidate-plan closure is a snapshot fence.  A journal tombstone for a
  // key already in the closed generation must not mutate that snapshot in
  // place: the caller has to roll the change into a new discovery generation
  // first.  Unknown keys are intentionally a no-op so replaying a tombstone
  // after a generation transition remains idempotent.
  QSqlQuery planState(database);
  if (!planState.prepare(QStringLiteral(
        "SELECT candidate_plan_state,generation FROM scan_discovery_sessions "
        "WHERE id=? AND state<>6")))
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
  planState.finish();
  if (planGeneration <= 0)
  {
    return fail(QStringLiteral("The discovery candidate generation is invalid."), errorMessage);
  }
  QSet<QByteArray> uniqueKeys;
  uniqueKeys.reserve(pathKeys.size());
  MembershipPrefixCache prefixCache;
  if (planWasClosed)
  {
    // Check the whole tombstone batch before issuing a DELETE.  This keeps a
    // mixed known/unknown batch atomic even when the caller owns an outer
    // journal transaction: a known current-generation key rejects the batch,
    // while a batch containing only historical/unknown keys is a no-op.
    QSqlQuery membership(database);
    if (!membership.prepare(QStringLiteral(
          "SELECT 1 FROM scan_discovery_candidate_membership "
          "WHERE session_id=? AND prefix_id=? AND leaf_hash=? AND plan_generation=? LIMIT 1")))
    {
      return fail(membership, errorMessage);
    }
    for (const QByteArray& key : pathKeys)
    {
      if (key.isEmpty())
      {
        return fail(QStringLiteral("A journal tombstone has an empty path key."), errorMessage);
      }
      if (uniqueKeys.contains(key))
      {
        continue;
      }
      uniqueKeys.insert(key);
      const CompactMembershipKeyParts parts =
        DurableScanState::compactMembershipKeyParts(key);
      const std::optional<qint64> prefixId =
        lookupMembershipPrefixId(database, sessionId, parts.dirKey, prefixCache, errorMessage);
      if (!prefixId.has_value())
      {
        return false;
      }
      if (*prefixId <= 0)
      {
        continue;
      }
      membership.bindValue(0, sessionId);
      membership.bindValue(1, *prefixId);
      membership.bindValue(2, parts.leafHash);
      membership.bindValue(3, planGeneration);
      if (!membership.exec())
      {
        return fail(membership, errorMessage);
      }
      if (membership.next())
      {
        membership.finish();
        return fail(
          QStringLiteral("The closed discovery candidate plan cannot remove paths."),
          errorMessage);
      }
      if (membership.lastError().isValid())
      {
        const QString queryError = membership.lastError().text();
        membership.finish();
        return fail(queryError, errorMessage);
      }
      membership.finish();
    }
    return true;
  }
  QSqlQuery remove(database);
  if (!remove.prepare(QStringLiteral(
        "DELETE FROM scan_discovery_candidate_membership "
        "WHERE session_id=? AND prefix_id=? AND leaf_hash=? AND plan_generation=("
        "SELECT generation FROM scan_discovery_sessions WHERE id=?)")))
  {
    return fail(remove, errorMessage);
  }
  QSqlQuery checked(database);
  if (!checked.prepare(QStringLiteral(
        "SELECT checked_generation FROM scan_discovery_candidate_membership "
        "WHERE session_id=? AND prefix_id=? AND leaf_hash=? AND plan_generation=? LIMIT 1")))
  {
    return fail(checked, errorMessage);
  }
  qint64 removed = 0;
  qint64 removedChecked = 0;
  for (const QByteArray& key : pathKeys)
  {
    if (key.isEmpty())
    {
      return fail(QStringLiteral("A journal tombstone has an empty path key."), errorMessage);
    }
    if (uniqueKeys.contains(key))
    {
      continue;
    }
    uniqueKeys.insert(key);
    const CompactMembershipKeyParts parts =
      DurableScanState::compactMembershipKeyParts(key);
    const std::optional<qint64> prefixId =
      lookupMembershipPrefixId(database, sessionId, parts.dirKey, prefixCache, errorMessage);
    if (!prefixId.has_value())
    {
      return false;
    }
    if (*prefixId <= 0)
    {
      continue;
    }
    checked.bindValue(0, sessionId);
    checked.bindValue(1, *prefixId);
    checked.bindValue(2, parts.leafHash);
    checked.bindValue(3, planGeneration);
    if (!checked.exec())
    {
      return fail(checked, errorMessage);
    }
    const bool wasChecked = checked.next()
                            && checked.value(0).toInt() == planGeneration;
    if (checked.lastError().isValid())
    {
      return fail(checked, errorMessage);
    }
    checked.finish();
    remove.bindValue(0, sessionId);
    remove.bindValue(1, *prefixId);
    remove.bindValue(2, parts.leafHash);
    remove.bindValue(3, sessionId);
    if (!remove.exec())
    {
      return fail(remove, errorMessage);
    }
    if (remove.numRowsAffected() == 1)
    {
      ++removed;
      if (wasChecked)
      {
        ++removedChecked;
      }
    }
    remove.finish();
  }
  if (!updateCandidatePlanAfterPathDelta(database, sessionId, 0, removed, errorMessage))
  {
    return false;
  }
  if (removedChecked > 0)
  {
    QSqlQuery updateChecked(database);
    if (!updateChecked.prepare(QStringLiteral(
          "UPDATE scan_discovery_sessions SET unique_checked_count=CASE "
          "WHEN unique_checked_count_valid=1 AND unique_checked_count>? "
          "THEN unique_checked_count-? "
          "WHEN unique_checked_count_valid=1 THEN 0 "
          "ELSE unique_checked_count END, updated_ms=? "
          "WHERE id=? AND generation=? AND state<>6")))
    {
      return fail(updateChecked, errorMessage);
    }
    updateChecked.bindValue(0, removedChecked);
    updateChecked.bindValue(1, removedChecked);
    updateChecked.bindValue(2, nowMs());
    updateChecked.bindValue(3, sessionId);
    updateChecked.bindValue(4, planGeneration);
    if (!updateChecked.exec() || updateChecked.numRowsAffected() != 1)
    {
      return fail(
        updateChecked.lastError().text().isEmpty()
          ? QStringLiteral("The unique checked counter could not be adjusted.")
          : updateChecked.lastError().text(),
        errorMessage);
    }
  }
  if (removedCount != nullptr)
  {
    *removedCount = removed;
  }
  return true;
}

std::optional<QVector<qint64>> normalizePreparedStageRunFileIds(
  const QVector<qint64>& fileIds,
  QString* errorMessage)
{
  if (fileIds.isEmpty())
  {
    fail(QStringLiteral("A Prepared stage-run marker requires an exact non-empty lease."), errorMessage);
    return std::nullopt;
  }
  if (fileIds.size() > kMaximumPendingDiscoveryFiles)
  {
    fail(QStringLiteral("A Prepared stage-run marker exceeds the bounded file-lease limit."), errorMessage);
    return std::nullopt;
  }
  QVector<qint64> normalized = fileIds;
  std::sort(normalized.begin(), normalized.end());
  for (qsizetype index = 0; index < normalized.size(); ++index)
  {
    if (normalized.at(index) <= 0
        || (index > 0 && normalized.at(index) == normalized.at(index - 1)))
    {
      fail(
        QStringLiteral("A Prepared stage-run marker contains duplicate or invalid file IDs."),
        errorMessage);
      return std::nullopt;
    }
  }
  return normalized;
}

QByteArray encodePreparedStageRunFileIds(const QVector<qint64>& fileIds)
{
  QByteArray encoded;
  for (qsizetype index = 0; index < fileIds.size(); ++index)
  {
    if (index != 0)
    {
      encoded.append(',');
    }
    encoded.append(QByteArray::number(fileIds.at(index)));
  }
  return encoded;
}

bool verifyPreparedStageRunLeasedIds(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<qint64>& fileIds,
  QString* errorMessage)
{
  for (qsizetype offset = 0; offset < fileIds.size(); offset += kDiscoveryFileCommitBatchSize)
  {
    const qsizetype count =
      qMin<qsizetype>(kDiscoveryFileCommitBatchSize, fileIds.size() - offset);
    QStringList placeholders;
    placeholders.reserve(count);
    for (qsizetype index = 0; index < count; ++index)
    {
      placeholders.push_back(QStringLiteral("?"));
    }
    QSqlQuery query(database);
    if (!query.prepare(QStringLiteral(
          "SELECT id FROM scan_discovery_files WHERE session_id=? AND state=1 AND id IN (%1)")
          .arg(placeholders.join(QLatin1Char(',')))))
    {
      return fail(query, errorMessage);
    }
    query.bindValue(0, sessionId);
    for (qsizetype index = 0; index < count; ++index)
    {
      query.bindValue(static_cast<int>(index + 1), fileIds.at(offset + index));
    }
    if (!query.exec())
    {
      return fail(query, errorMessage);
    }
    QSet<qint64> found;
    while (query.next())
    {
      found.insert(query.value(0).toLongLong());
    }
    if (query.lastError().isValid())
    {
      return fail(query, errorMessage);
    }
    if (found.size() != count)
    {
      return fail(
        QStringLiteral(
          "A Prepared stage-run marker attempted to claim a file that is not leased by its session."),
        errorMessage);
    }
  }
  return true;
}

}  // namespace

namespace durable_scan_internal {

qint64 nowMs()
{
  return QDateTime::currentMSecsSinceEpoch();
}

// A caller-selected per-transaction projected WAL allowance, bounded to the
// idle-cleanup maximum. Passive-checkpoint ceilings still apply on top.
qint64 gcWalGrowthBudget(const qint64 requested) noexcept
{
  return std::clamp<qint64>(requested, 1LL * 1024LL * 1024LL, kIdleCleanupWalBudgetBytes);
}

std::optional<qint64> databaseWalBytes(
  const QSqlDatabase& database, QString* errorMessage)
{
  const QString databasePath = database.databaseName();
  if (
    databasePath.isEmpty() || databasePath == QStringLiteral(":memory:")
    || databasePath.startsWith(QStringLiteral("file::memory:"), Qt::CaseInsensitive))
  {
    return qint64{0};
  }
  const WalFileSizeResult inspected = DurableScanState::inspectWalFileSize(databasePath);
  if (!inspected.known)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = inspected.errorMessage;
    }
    return std::nullopt;
  }
  return inspected.bytes;
}

qint64 saturatingAdd(const qint64 left, const qint64 right) noexcept
{
  if (right > 0 && left > std::numeric_limits<qint64>::max() - right)
  {
    return std::numeric_limits<qint64>::max();
  }
  return left + right;
}

bool fail(const QString& message, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    *errorMessage = message;
  }
  return false;
}

bool fail(const QSqlQuery& query, QString* errorMessage)
{
  return fail(query.lastError().text(), errorMessage);
}

bool rollback(QSqlDatabase& database, const QString& message, QString* errorMessage)
{
  database.rollback();
  return fail(message, errorMessage);
}

bool rollback(QSqlDatabase& database, const QSqlQuery& query, QString* errorMessage)
{
  return rollback(database, query.lastError().text(), errorMessage);
}

bool validIdentity(const QByteArray& value, const qsizetype size) noexcept
{
  return value.size() == size;
}

bool verifyJournalCandidatePlanIdentity(
  const QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  QString* errorMessage)
{
  if (sessionId <= 0 || expectedIdentity.generation <= 0
      || expectedIdentity.configurationDigest.isEmpty())
  {
    return fail(QStringLiteral("The journal candidate plan identity is invalid."), errorMessage);
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT generation,authorization_epoch,configuration_digest,state "
        "FROM scan_discovery_sessions WHERE id=? AND state NOT IN (5,6)")))
  {
    return fail(query, errorMessage);
  }
  query.bindValue(0, sessionId);
  if (!query.exec() || !query.next())
  {
    return fail(
      query.lastError().text().isEmpty() ? QStringLiteral("The journal candidate session was not found.")
                                         : query.lastError().text(),
      errorMessage);
  }
  if (query.value(0).toInt() != expectedIdentity.generation
      || query.value(1).toULongLong() != expectedIdentity.authorizationEpoch
      || query.value(2).toByteArray() != expectedIdentity.configurationDigest)
  {
    return fail(QStringLiteral("The journal candidate plan identity is stale."), errorMessage);
  }
  return true;
}

QByteArray encodeCompactDiscoveryLeafKey(QStringView leafName)
{
  // A short, versioned UTF-16LE component key preserves exact Windows code
  // units (including case-distinct names on case-sensitive NTFS directories)
  // without repeating the scope and every ancestor component.  Callers must
  // pass a component already accepted by validateWindowsPathComponent.
  QByteArray key;
  key.reserve(3 + leafName.size() * 2);
  key.append('L');
  key.append('K');
  key.append(static_cast<char>(1));
  for (const QChar character : leafName)
  {
    const ushort codeUnit = character.unicode();
    key.append(static_cast<char>(codeUnit & 0xffU));
    key.append(static_cast<char>((codeUnit >> 8U) & 0xffU));
  }
  return key;
}

std::optional<QByteArray> compactDiscoveryLeafKey(QStringView leafName)
{
  if (!validateWindowsPathComponent(leafName))
  {
    return std::nullopt;
  }
  return encodeCompactDiscoveryLeafKey(leafName);
}

bool matchesCompactDiscoveryLeafKey(QStringView leafName, QByteArrayView leafKey)
{
  const qsizetype expectedSize = 3 + leafName.size() * 2;
  if (leafKey.size() != expectedSize || leafKey[0] != 'L' || leafKey[1] != 'K'
      || static_cast<unsigned char>(leafKey[2]) != 1U)
  {
    return false;
  }
  if (!validateWindowsPathComponent(leafName))
  {
    return false;
  }
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
  return std::memcmp(
           leafKey.constData() + 3,
           leafName.utf16(),
           static_cast<size_t>(leafName.size()) * sizeof(char16_t))
         == 0;
#else
  for (qsizetype i = 0; i < leafName.size(); ++i)
  {
    const ushort codeUnit = leafName.at(i).unicode();
    if (static_cast<unsigned char>(leafKey[3 + i * 2]) != (codeUnit & 0xffU)
        || static_cast<unsigned char>(leafKey[3 + i * 2 + 1]) != ((codeUnit >> 8U) & 0xffU))
    {
      return false;
    }
  }
  return true;
#endif
}

std::optional<QString> compactDiscoveryLeafName(QStringView relativePath)
{
  // Equivalent to normalizing separators, trimming leading separators and
  // taking the final component, without materializing a normalized copy.
  qsizetype separator = relativePath.size() - 1;
  while (separator >= 0 && relativePath.at(separator) != QLatin1Char('/')
         && relativePath.at(separator) != QLatin1Char('\\'))
  {
    --separator;
  }
  const QStringView leaf = relativePath.sliced(separator + 1);
  if (leaf.isEmpty() || !validateWindowsPathComponent(leaf))
  {
    return std::nullopt;
  }
  return leaf.toString();
}

bool materializeCompactDiscoveryPath(
  const QString& directoryPath,
  const QString& scopeLocator,
  const QString& leafName,
  const QByteArray& leafKey,
  QString* relativePath,
  QByteArray* pathKey)
{
  const auto expectedLeafKey = compactDiscoveryLeafKey(QStringView(leafName));
  if (!expectedLeafKey || *expectedLeafKey != leafKey)
  {
    return false;
  }
  const QString relative = compactDiscoveryRelativePath(
    QStringView(directoryPath), QStringView(leafName));
  QString absolute = QDir::fromNativeSeparators(scopeLocator);
  if (absolute.isEmpty())
  {
    return false;
  }
  if (!absolute.endsWith(QLatin1Char('/')))
  {
    absolute += QLatin1Char('/');
  }
  absolute += relative;
  const auto absoluteKey = binaryPathKeyForDatabase(QStringView(absolute));
  if (!absoluteKey)
  {
    return false;
  }
  if (relativePath != nullptr)
  {
    *relativePath = relative;
  }
  if (pathKey != nullptr)
  {
    *pathKey = *absoluteKey;
  }
  return true;
}

QString nonNullMembershipText(const QString& value)
{
  return value.isNull() ? QString::fromLatin1("", 0) : value;
}

std::optional<qint64> lookupMembershipPrefixId(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QString& dirKey,
  MembershipPrefixCache& cache,
  QString* errorMessage)
{
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The membership prefix session is invalid."), errorMessage);
    return std::nullopt;
  }
  cache.resetForSession(sessionId);
  const QString safeDirKey = nonNullMembershipText(dirKey);
  if (cache.lastPrefixId >= 0 && cache.lastDirKey == safeDirKey)
  {
    return cache.lastPrefixId;
  }
  const qint64 cached = cache.ids.value(safeDirKey, -1);
  if (cached >= 0)
  {
    cache.lastDirKey = safeDirKey;
    cache.lastPrefixId = cached;
    return cached;
  }

  QSqlQuery select(database);
  if (!select.prepare(QStringLiteral(
        "SELECT id FROM scan_discovery_membership_prefixes WHERE session_id=? AND dir_key=?")))
  {
    fail(select, errorMessage);
    return std::nullopt;
  }
  select.bindValue(0, sessionId);
  select.bindValue(1, safeDirKey);
  if (!select.exec())
  {
    fail(select, errorMessage);
    return std::nullopt;
  }
  qint64 prefixId = 0;
  if (select.next())
  {
    prefixId = select.value(0).toLongLong();
    if (prefixId <= 0)
    {
      fail(QStringLiteral("The membership prefix identifier is invalid."), errorMessage);
      return std::nullopt;
    }
  }
  else if (select.lastError().isValid())
  {
    fail(select, errorMessage);
    return std::nullopt;
  }
  cache.ids.insert(safeDirKey, prefixId);
  cache.lastDirKey = safeDirKey;
  cache.lastPrefixId = prefixId;
  return prefixId;
}

QString escapeSqlLikeWithBang(QString value)
{
  value.replace(u'!', QStringLiteral("!!"));
  value.replace(u'%', QStringLiteral("!%"));
  value.replace(u'_', QStringLiteral("!_"));
  return value;
}

QString joinedDirectoryLocator(const QString& scopeLocator, const QString& relativePath)
{
  if (relativePath.isEmpty() || relativePath == QStringLiteral("."))
  {
    return QDir::fromNativeSeparators(scopeLocator);
  }
  return QDir::fromNativeSeparators(QDir(scopeLocator).filePath(relativePath));
}

// Issue rows are keyed by the stable scope path key, but resolution and retry
// joins also use the scope ordinal.  Re-derive the ordinal from the session's
// current scopes (ordinals shift when locations are added or removed), and
// close active issues whose location is no longer an enabled included scope:
// no traversal of this session can ever settle them.
bool normalizeDirectoryIssuesInTransaction(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  QSqlQuery remap(database);
  remap.prepare(QStringLiteral(
    "UPDATE scan_directory_issues SET scope_ordinal=("
    "SELECT scope.ordinal FROM scan_discovery_scopes AS scope "
    "WHERE scope.session_id=scan_directory_issues.session_id AND scope.scope_kind=0 "
    "AND scope.path_key=scan_directory_issues.scope_path_key) "
    "WHERE session_id=? AND EXISTS(SELECT 1 FROM scan_discovery_scopes AS scope "
    "WHERE scope.session_id=scan_directory_issues.session_id AND scope.scope_kind=0 "
    "AND scope.path_key=scan_directory_issues.scope_path_key "
    "AND scope.ordinal<>scan_directory_issues.scope_ordinal)"));
  remap.bindValue(0, sessionId);
  if (!remap.exec())
  {
    return fail(remap, errorMessage);
  }
  QSqlQuery retired(database);
  retired.prepare(QStringLiteral(
    "UPDATE scan_directory_issues SET resolution=1, resolved_ms=? "
    "WHERE session_id=? AND resolution=0 AND NOT EXISTS("
    "SELECT 1 FROM scan_discovery_scopes AS scope "
    "WHERE scope.session_id=scan_directory_issues.session_id AND scope.scope_kind=0 "
    "AND scope.enabled=1 AND scope.path_key=scan_directory_issues.scope_path_key)"));
  retired.bindValue(0, nowMs());
  retired.bindValue(1, sessionId);
  if (!retired.exec())
  {
    return fail(retired, errorMessage);
  }
  return true;
}

// Removes cached index rows for a locator and everything beneath it: the
// published file rows and their cache-validation state.  Used when a path
// leaves the scan contract (removed or excluded location) and when a
// directory is found deleted, moved away, or replaced, so files that no
// longer exist there never linger as duplicate candidates.  Every cached row
// carries a canonical binary path key, so the indexed key range is complete.
bool pruneCachedLocatorInTransaction(QSqlDatabase& database, const QString& locator)
{
  const auto parsed = dedup::parseWindowsAbsoluteLocator(QStringView(locator));
  if (!parsed)
  {
    return false;
  }
  const QByteArray exactKey = parsed->binaryKey();
  QByteArray descendantPrefix = exactKey;
  if (!parsed->lexical().endsWith(u'/'))
  {
    descendantPrefix.append('/');
    descendantPrefix.append('\0');
  }
  QByteArray descendantUpper = descendantPrefix;
  qsizetype upperIndex = descendantUpper.size() - 1;
  while (upperIndex >= 0
         && static_cast<unsigned char>(descendantUpper.at(upperIndex)) == 0xffU)
  {
    --upperIndex;
  }
  if (upperIndex < 0)
  {
    return false;
  }
  descendantUpper[upperIndex] = static_cast<char>(
    static_cast<unsigned char>(descendantUpper.at(upperIndex)) + 1U);
  descendantUpper.truncate(upperIndex + 1);
  if (const auto splitKey = dedup::splitBinaryPathKey(exactKey))
  {
    QSqlQuery pruneExactFile(database);
    if (!pruneExactFile.prepare(QStringLiteral(
          "DELETE FROM files "
          "WHERE dir_id=(SELECT dir_id FROM file_directories WHERE dir_key=?) AND leaf_name=?")))
    {
      return false;
    }
    pruneExactFile.bindValue(0, splitKey->dirKey);
    pruneExactFile.bindValue(1, splitKey->leafName);
    if (!pruneExactFile.exec())
    {
      return false;
    }
  }
  {
    QSqlQuery pruneDescendantFiles(database);
    if (!pruneDescendantFiles.prepare(QStringLiteral(
          "DELETE FROM files "
          "WHERE dir_id IN (SELECT dir_id FROM file_directories WHERE dir_key>=? AND dir_key<?)")))
    {
      return false;
    }
    pruneDescendantFiles.bindValue(0, descendantPrefix);
    pruneDescendantFiles.bindValue(1, descendantUpper);
    if (!pruneDescendantFiles.exec())
    {
      return false;
    }
  }
  const auto pruneTable = [&](const QString& tableName) {
    QSqlQuery prune(database);
    if (!prune.prepare(
          QStringLiteral("DELETE FROM %1 WHERE path_key=? OR (path_key>=? AND path_key<?)")
            .arg(tableName)))
    {
      return false;
    }
    prune.bindValue(0, exactKey);
    prune.bindValue(1, descendantPrefix);
    prune.bindValue(2, descendantUpper);
    return prune.exec();
  };
  return pruneTable(QStringLiteral("cache_validation_findings"))
         && pruneTable(QStringLiteral("cache_validation_requeue"));
}

QString completedSessionActiveWorkSql()
{
  return QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM scan_discovery_files WHERE session_id=? AND state IN (0,1)) "
        "OR EXISTS(SELECT 1 FROM scan_discovery_dirs WHERE session_id=? AND state IN (0,1,2)) "
        "OR EXISTS(SELECT 1 FROM scan_discovery_file_spool WHERE session_id=?) "
        "OR EXISTS(SELECT 1 FROM scan_directory_completion_queue WHERE session_id=?) "
        "OR EXISTS(SELECT 1 FROM scan_discovery_journal_candidates "
        "INDEXED BY idx_scan_discovery_journal_candidates_active_path "
        "WHERE session_id=? AND state IN (0,1)) "
        "OR EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume WHERE volume.session_id=? AND ("
        "(volume.journal_supported=1 AND (volume.state=1 OR volume.fence_usn=0 OR volume.cursor_usn<>volume.fence_usn)) "
        "OR (volume.journal_supported=0 AND volume.state<>3) "
        "OR EXISTS(SELECT 1 FROM scan_change_queue AS change INDEXED BY idx_scan_change_queue_pending "
        "WHERE change.session_id=volume.session_id AND change.volume_key=volume.volume_key AND change.state=0))) "
        "OR EXISTS(SELECT 1 FROM scan_discovery_volume_deferrals WHERE session_id=? AND is_deferred=1) "
        "OR EXISTS(SELECT 1 FROM scan_directory_issues WHERE session_id=? AND resolution=0)");
}

std::optional<qint64> compactGcWalBytesPerRow(
  QSqlDatabase& database, QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.exec(QStringLiteral("PRAGMA page_size")) || !query.next())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  const qint64 pageSize = query.value(0).toLongLong();
  if (pageSize <= 0 || pageSize > 65'536)
  {
    fail(QStringLiteral("The database page size is invalid during bounded cleanup."), errorMessage);
    return std::nullopt;
  }
  return std::max<qint64>(16LL * 1024LL, 4 * (pageSize + 24));
}

QString compactGcFileRowPredicate(
  const QString& alias,
  const bool files,
  const bool checkCloudWork,
  const bool allowPendingState)
{
  // This is a size/dependency prefilter. Reduced charging also requires the
  // bounded leaf fields to pass compactDiscoveryLeafKey identity validation.
  QString fileChecks;
  if (files)
  {
    fileChecks = allowPendingState ? QStringLiteral(" AND %1.state IN (0,2,3)")
                                   : QStringLiteral(" AND %1.state IN (2,3)");
    fileChecks = fileChecks.arg(alias);
    if (checkCloudWork)
    {
      fileChecks += QStringLiteral(
        " AND NOT EXISTS(SELECT 1 FROM scan_discovery_cloud_work AS cloud "
        "WHERE cloud.file_id=%1.id)")
                      .arg(alias);
    }
  }
  const QString errorBytes = files
    ? QStringLiteral("+length(CAST(%1.error AS BLOB))").arg(alias)
    : QString{};
  return QStringLiteral(
    "%1.relative_path IS NULL AND %1.path_key IS NULL "
    "AND typeof(%1.leaf_name)='text' AND length(%1.leaf_name)>0 "
    "AND typeof(%1.leaf_key)='blob' AND length(%1.leaf_key)>0 "
    "AND length(CAST(%1.leaf_name AS BLOB))+length(%1.leaf_key)%2<=2048%3")
    .arg(alias, errorBytes, fileChecks);
}

std::optional<GcNumericPage> selectBudgetedGcFilePage(
  QSqlDatabase& database, const QString& tableName, const qint64 sessionId,
  const qint64 cursor, const int maximumRows, const qint64 availableWalBytes,
  const qint64 compactRowCharge, QString* errorMessage,
  const bool checkCloudWork, const bool allowPendingState)
{
  Q_UNUSED(cursor);
  if (tableName != QStringLiteral("scan_discovery_files"))
  {
    fail(QStringLiteral("The budgeted cleanup table is invalid."), errorMessage);
    return std::nullopt;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT file.id,(%1),"
        "CASE WHEN length(file.leaf_name)<=2048 THEN file.leaf_name ELSE NULL END,"
        "CASE WHEN length(file.leaf_key)<=2048 THEN file.leaf_key ELSE NULL END,file.state "
        "FROM scan_discovery_files AS file INDEXED BY idx_scan_discovery_files_pending "
        "WHERE file.session_id=? ORDER BY file.state,file.id LIMIT ?")
        .arg(compactGcFileRowPredicate(
          QStringLiteral("file"), true, checkCloudWork, allowPendingState))))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  const int cappedLimit = (std::min)(maximumRows, kGcFileSubpageRows);
  query.bindValue(0, sessionId);
  query.bindValue(1, cappedLimit);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  GcNumericPage page;
  page.ids.reserve(cappedLimit);
  while (query.next())
  {
    ++page.rowsExamined;
    // The length-capped CASE keeps oversized fields out of host memory while
    // evaluating the prefilter once per row. Validate leaf identity before
    // admitting the compact charge; malformed rows still fall back cleanly.
    bool compact = false;
    if (query.value(1).toBool())
    {
      const QString leafName = query.value(2).toString();
      const QByteArray leafKey = query.value(3).toByteArray();
      compact = matchesCompactDiscoveryLeafKey(QStringView(leafName), QByteArrayView(leafKey));
    }
    const qint64 charge = compact ? compactRowCharge : 1024LL * 1024LL;
    if (charge > availableWalBytes - page.projectedWalBytes)
    {
      page.budgetExhausted = true;
      break;
    }
    const int rowState = query.value(4).toInt();
    if (page.ids.isEmpty())
    {
      page.uniformState = true;
      page.stateValue = rowState;
    }
    else if (page.uniformState && rowState != page.stateValue)
    {
      page.uniformState = false;
    }
    page.ids.push_back(query.value(0).toLongLong());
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

std::optional<QVector<qint64>> selectSupersededSessionNumericPage(
  QSqlDatabase& database,
  const QString& tableName,
  const QString& idColumn,
  const qint64 sessionId,
  const qint64 cursor,
  const int maximumRows,
  const QString& predicate,
  const bool useCursor,
  QString* errorMessage)
{
  QSqlQuery query(database);
  // These phases delete each selected row, so restarting at the first
  // remaining index entry is resumable without an id-order scan/sort.
  const bool filesByState = tableName == QStringLiteral("scan_discovery_files");
  const bool changesByIdentity = tableName == QStringLiteral("scan_change_queue");
  const bool journalByIdentity = tableName == QStringLiteral("scan_discovery_journal_candidates");
  const bool effectiveCursor = useCursor && !filesByState && !changesByIdentity;
  const QString order = filesByState ? QStringLiteral("state,id")
                        : changesByIdentity ? QStringLiteral("volume_key,usn,file_id,reason_mask")
                        : journalByIdentity ? QStringLiteral("generation,volume_key,source_usn,operation,path_key")
                                            : idColumn;
  const QString indexClause = filesByState
    ? QStringLiteral(" INDEXED BY idx_scan_discovery_files_pending") : QString{};
  const QString cursorClause = effectiveCursor ? QStringLiteral(" AND %1 > ?").arg(idColumn) : QString{};
  if (!query.prepare(
        QStringLiteral("SELECT %1 FROM %2%3 WHERE session_id=?%4%5 ORDER BY %6 LIMIT ?")
          .arg(idColumn, tableName, indexClause, cursorClause, predicate, order)))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  int bindIndex = 0;
  query.bindValue(bindIndex++, sessionId);
  if (effectiveCursor)
  {
    query.bindValue(bindIndex++, cursor);
  }
  query.bindValue(bindIndex, maximumRows);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  QVector<qint64> result;
  result.reserve(maximumRows);
  while (query.next())
  {
    result.push_back(query.value(0).toLongLong());
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return result;
}

std::optional<QVector<qint64>> selectGcDirectoryCandidates(
  QSqlDatabase& database, const qint64 sessionId, const qint64 cursor,
  const int maximumRows, QString* errorMessage, const bool completedOnly)
{
  QVector<qint64> result;
  result.reserve(maximumRows * 3);
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT id FROM scan_discovery_dirs INDEXED BY idx_scan_discovery_dirs_frontier "
        "WHERE session_id=? AND state=? AND id>? ORDER BY id LIMIT ?")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  for (const int state : {0, 2, 3})
  {
    if (completedOnly && state != 3)
      continue;
    query.bindValue(0, sessionId);
    query.bindValue(1, state);
    query.bindValue(2, cursor);
    query.bindValue(3, maximumRows);
    if (!query.exec())
    {
      fail(query, errorMessage);
      return std::nullopt;
    }
    while (query.next())
      result.push_back(query.value(0).toLongLong());
    if (query.lastError().isValid())
    {
      fail(query, errorMessage);
      return std::nullopt;
    }
    query.finish();
  }
  std::sort(result.begin(), result.end());
  if (result.size() > maximumRows)
    result.resize(maximumRows);
  return result;
}

std::optional<bool> sessionTableHasRows(
  QSqlDatabase& database, const QString& tableName, const qint64 sessionId, QString* errorMessage)
{
  QSqlQuery existsQuery(database);
  if (!existsQuery.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM %1 WHERE session_id=? LIMIT 1)").arg(tableName)))
  {
    fail(existsQuery, errorMessage);
    return std::nullopt;
  }
  existsQuery.bindValue(0, sessionId);
  if (!existsQuery.exec() || !existsQuery.next())
  {
    fail(existsQuery, errorMessage);
    return std::nullopt;
  }
  return existsQuery.value(0).toBool();
}

std::optional<qint64> deleteGcDeletableDirectories(
  QSqlDatabase& database, const qint64 sessionId,
  const QVector<qint64>& candidates, QString* errorMessage, const bool completedOnly,
  const bool checkFiles, const bool checkSpool,
  const bool checkCompletionQueue)
{
  if (candidates.isEmpty())
    return qint64{0};
  QString extraChecks;
  if (checkFiles)
  {
    extraChecks += QStringLiteral(
      "AND NOT EXISTS(SELECT 1 FROM scan_discovery_files AS file "
      "WHERE file.directory_id=scan_discovery_dirs.id) ");
  }
  if (checkSpool)
  {
    extraChecks += QStringLiteral(
      "AND NOT EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
      "WHERE spool.session_id=scan_discovery_dirs.session_id "
      "AND spool.directory_id=scan_discovery_dirs.id) ");
  }
  if (checkCompletionQueue)
  {
    extraChecks += QStringLiteral(
      "AND NOT EXISTS(SELECT 1 FROM scan_directory_completion_queue AS queue "
      "WHERE queue.directory_id=scan_discovery_dirs.id) ");
  }
  constexpr qsizetype kDeleteChunkSize = 512;
  qint64 totalRemoved = 0;
  for (qsizetype offset = 0; offset < candidates.size(); offset += kDeleteChunkSize)
  {
    const qsizetype count = std::min<qsizetype>(kDeleteChunkSize, candidates.size() - offset);
    QStringList placeholders;
    placeholders.reserve(count);
    for (qsizetype i = 0; i < count; ++i)
      placeholders.push_back(QStringLiteral("?"));
    QSqlQuery remove(database);
    if (!remove.prepare(QStringLiteral(
          "DELETE FROM scan_discovery_dirs NOT INDEXED "
          "WHERE id IN (%1) AND session_id=? AND state<>1 "
          "AND (?=0 OR (state=3 AND error='')) "
          "AND NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
          "WHERE child.parent_directory_id=scan_discovery_dirs.id) "
          "%2")
          .arg(placeholders.join(QLatin1Char(',')), extraChecks)))
    {
      fail(remove, errorMessage);
      return std::nullopt;
    }
    int bindIndex = 0;
    for (qsizetype i = 0; i < count; ++i)
      remove.bindValue(bindIndex++, candidates.at(offset + i));
    remove.bindValue(bindIndex++, sessionId);
    remove.bindValue(bindIndex++, completedOnly ? 1 : 0);
    if (!remove.exec())
    {
      fail(remove, errorMessage);
      return std::nullopt;
    }
    const qint64 chunkRemoved = remove.numRowsAffected();
    if (chunkRemoved < 0 || chunkRemoved > count)
    {
      fail(
        QStringLiteral("A superseded-session directory cleanup slice reported an invalid row count."),
        errorMessage);
      return std::nullopt;
    }
    remove.finish();
    totalRemoved += chunkRemoved;
  }
  return totalRemoved;
}

bool deleteSupersededSessionNumericPage(
  QSqlDatabase& database,
  const QString& tableName,
  const QString& idColumn,
  const qint64 sessionId,
  const QVector<qint64>& ids,
  qint64* rowsRemoved,
  QString* errorMessage)
{
  if (rowsRemoved != nullptr)
  {
    *rowsRemoved = 0;
  }
  if (ids.isEmpty())
  {
    return true;
  }
  constexpr qsizetype kDeleteChunkSize = 512;
  const QString rowidLookup = idColumn == QStringLiteral("id")
    ? QStringLiteral(" NOT INDEXED") : QString{};
  qint64 totalRemoved = 0;
  for (qsizetype offset = 0; offset < ids.size(); offset += kDeleteChunkSize)
  {
    const qsizetype count = std::min<qsizetype>(kDeleteChunkSize, ids.size() - offset);
    QStringList placeholders;
    placeholders.reserve(count);
    for (qsizetype index = 0; index < count; ++index)
    {
      placeholders.push_back(QStringLiteral("?"));
    }
    QSqlQuery query(database);
    // SQLite may otherwise choose the session/state index and test every row in
    // a large session against the bounded IN list. All numeric `id` frontiers are
    // rowid tables; NOT INDEXED still permits their INTEGER PRIMARY KEY probes.
    if (!query.prepare(QStringLiteral("DELETE FROM %1%2 WHERE session_id=? AND %3 IN (%4)")
                         .arg(tableName, rowidLookup, idColumn, placeholders.join(QLatin1Char(',')))))
    {
      return fail(query, errorMessage);
    }
    query.bindValue(0, sessionId);
    for (qsizetype index = 0; index < count; ++index)
    {
      query.bindValue(static_cast<int>(index + 1), ids.at(offset + index));
    }
    if (!query.exec())
    {
      return fail(query, errorMessage);
    }
    const qint64 chunkRemoved = query.numRowsAffected();
    if (chunkRemoved != count)
    {
      return fail(
        QStringLiteral("A superseded-session frontier page changed concurrently."), errorMessage);
    }
    totalRemoved += chunkRemoved;
  }
  if (rowsRemoved != nullptr)
  {
    *rowsRemoved = totalRemoved;
  }
  return true;
}

bool deleteBudgetedGcFilePage(
  QSqlDatabase& database,
  const QString& tableName,
  const qint64 sessionId,
  const GcNumericPage& page,
  qint64* rowsRemoved,
  QString* errorMessage)
{
  if (rowsRemoved != nullptr)
    *rowsRemoved = 0;
  if (tableName != QStringLiteral("scan_discovery_files"))
    return fail(QStringLiteral("The budgeted cleanup table is invalid."), errorMessage);
  if (page.ids.isEmpty())
    return true;
  if (page.uniformState)
  {
    QSqlQuery query(database);
    if (!query.prepare(QStringLiteral(
          "DELETE FROM scan_discovery_files "
          "INDEXED BY idx_scan_discovery_files_pending "
          "WHERE session_id=? AND state=? AND id>=? AND id<=?")))
      return fail(query, errorMessage);
    query.bindValue(0, sessionId);
    query.bindValue(1, page.stateValue);
    query.bindValue(2, page.ids.constFirst());
    query.bindValue(3, page.ids.constLast());
    if (!query.exec())
      return fail(query, errorMessage);
    if (query.numRowsAffected() != page.ids.size())
      return fail(
        QStringLiteral("A superseded-session frontier page changed concurrently."), errorMessage);
    if (rowsRemoved != nullptr)
      *rowsRemoved = query.numRowsAffected();
    return true;
  }
  return deleteSupersededSessionNumericPage(
    database, tableName, QStringLiteral("id"), sessionId, page.ids, rowsRemoved, errorMessage);
}

std::optional<QVector<MembershipGcKey>> selectSupersededSessionMembershipPage(
  QSqlDatabase& database,
  const qint64 sessionId,
  const qint64 afterPrefixId,
  const QByteArray& afterLeafHash,
  const int maximumRows,
  QString* errorMessage)
{
  QSqlQuery query(database);
  const bool hasCursor = afterPrefixId > 0 && !afterLeafHash.isEmpty();
  if (!query.prepare(
        QStringLiteral(
          "SELECT prefix_id,leaf_hash FROM scan_discovery_candidate_membership "
          "WHERE session_id=?%1 ORDER BY prefix_id,leaf_hash LIMIT ?")
          .arg(hasCursor ? QStringLiteral(" AND (prefix_id,leaf_hash)>(?,?)")
                         : QStringLiteral(""))))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  if (hasCursor)
  {
    query.bindValue(1, afterPrefixId);
    query.bindValue(2, afterLeafHash);
    query.bindValue(3, maximumRows);
  }
  else
  {
    query.bindValue(1, maximumRows);
  }
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  QVector<MembershipGcKey> result;
  result.reserve(maximumRows);
  while (query.next())
  {
    result.push_back(MembershipGcKey{query.value(0).toLongLong(), query.value(1).toByteArray()});
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  if (result.isEmpty() && hasCursor)
  {
    return selectSupersededSessionMembershipPage(
      database, sessionId, 0, QByteArray{}, maximumRows, errorMessage);
  }
  return result;
}

bool deleteSupersededSessionMembershipPage(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<MembershipGcKey>& keys,
  qint64* rowsRemoved,
  QString* errorMessage)
{
  if (rowsRemoved != nullptr)
  {
    *rowsRemoved = 0;
  }
  if (keys.isEmpty())
  {
    return true;
  }
  // The page is the contiguous ORDER BY (prefix_id, leaf_hash) slice selected
  // in this same write transaction, so one PK range delete removes it cleanly.
  const MembershipGcKey& first = keys.constFirst();
  const MembershipGcKey& last = keys.constLast();
  QSqlQuery query(database);
  if (first.prefixId == last.prefixId)
  {
    if (!query.prepare(QStringLiteral(
          "DELETE FROM scan_discovery_candidate_membership "
          "WHERE session_id=? AND prefix_id=? AND leaf_hash>=? AND leaf_hash<=?")))
    {
      return fail(query, errorMessage);
    }
    query.bindValue(0, sessionId);
    query.bindValue(1, first.prefixId);
    query.bindValue(2, first.leafHash);
    query.bindValue(3, last.leafHash);
  }
  else
  {
    if (!query.prepare(QStringLiteral(
          "DELETE FROM scan_discovery_candidate_membership "
          "WHERE session_id=? "
          "AND (prefix_id,leaf_hash)>=(?,?) "
          "AND (prefix_id,leaf_hash)<=(?,?)")))
    {
      return fail(query, errorMessage);
    }
    query.bindValue(0, sessionId);
    query.bindValue(1, first.prefixId);
    query.bindValue(2, first.leafHash);
    query.bindValue(3, last.prefixId);
    query.bindValue(4, last.leafHash);
  }
  if (!query.exec())
  {
    return fail(query, errorMessage);
  }
  const qint64 removed = query.numRowsAffected();
  if (removed != keys.size())
  {
    return fail(
      QStringLiteral("A superseded-session membership page changed concurrently."),
      errorMessage);
  }
  if (rowsRemoved != nullptr)
  {
    *rowsRemoved = removed;
  }
  return true;
}

std::optional<QVector<qint64>> selectSupersededSessionMembershipPrefixPage(
  QSqlDatabase& database,
  const qint64 sessionId,
  const qint64 afterId,
  const int maximumRows,
  QString* errorMessage)
{
  QSqlQuery query(database);
  const bool hasCursor = afterId > 0;
  if (!query.prepare(
        QStringLiteral(
          "SELECT id FROM scan_discovery_membership_prefixes WHERE session_id=?%1 "
          "ORDER BY id LIMIT ?")
          .arg(hasCursor ? QStringLiteral(" AND id>?") : QStringLiteral(""))))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  if (hasCursor)
  {
    query.bindValue(1, afterId);
    query.bindValue(2, maximumRows);
  }
  else
  {
    query.bindValue(1, maximumRows);
  }
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  QVector<qint64> result;
  result.reserve(maximumRows);
  while (query.next())
  {
    result.push_back(query.value(0).toLongLong());
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  if (result.isEmpty() && hasCursor)
  {
    return selectSupersededSessionMembershipPrefixPage(
      database, sessionId, 0, maximumRows, errorMessage);
  }
  return result;
}

bool deleteSupersededSessionMembershipPrefixPage(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<qint64>& ids,
  qint64* rowsRemoved,
  QString* errorMessage)
{
  if (rowsRemoved != nullptr)
  {
    *rowsRemoved = 0;
  }
  if (ids.isEmpty())
  {
    return true;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "DELETE FROM scan_discovery_membership_prefixes "
        "WHERE session_id=? AND id>=? AND id<=?")))
  {
    return fail(query, errorMessage);
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, ids.constFirst());
  query.bindValue(2, ids.constLast());
  if (!query.exec())
  {
    return fail(query, errorMessage);
  }
  const qint64 removed = query.numRowsAffected();
  if (removed != ids.size())
  {
    return fail(
      QStringLiteral("A superseded-session membership prefix page changed concurrently."),
      errorMessage);
  }
  if (rowsRemoved != nullptr)
  {
    *rowsRemoved = removed;
  }
  return true;
}

std::optional<DirectoryCompletionDrainResult> drainDirectoryCompletionQueueInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int maximumRows,
  QString* errorMessage)
{
  if (sessionId <= 0 || maximumRows <= 0 || maximumRows > kDirectoryCompletionBatchSize)
  {
    fail(QStringLiteral("The directory-completion drain request is invalid."), errorMessage);
    return std::nullopt;
  }
  DirectoryCompletionDrainResult result;
  int remainingBudget = maximumRows;
  while (remainingBudget > 0)
  {
    if (!prepareDirectoryCompletionScratch(database, errorMessage))
    {
      return std::nullopt;
    }

    QSqlQuery page(database);
    page.prepare(QStringLiteral(
      "INSERT INTO temp.dedup_directory_completion_page(directory_id,parent_directory_id) "
      "SELECT queue.directory_id,directory.parent_directory_id "
      "FROM scan_directory_completion_queue AS queue "
      // The completion queue is the bounded driver.  Keep it outermost so a
      // large directory frontier cannot be scanned before the small queued
      // page is consulted.
      "CROSS JOIN scan_discovery_dirs AS directory "
      "WHERE queue.session_id=? AND directory.id=queue.directory_id "
      "AND directory.session_id=queue.session_id "
      "ORDER BY queue.directory_id LIMIT ?"));
    page.bindValue(0, sessionId);
    page.bindValue(1, remainingBudget);
    if (!page.exec())
    {
      fail(page, errorMessage);
      return std::nullopt;
    }
    const qint64 pageRows = qMax<qint64>(0, page.numRowsAffected());
    if (pageRows == 0)
    {
      break;
    }
    result.queueRowsProcessed += pageRows;
    remainingBudget -= static_cast<int>(pageRows);

    QSqlQuery eligible(database);
    eligible.prepare(QStringLiteral(
      "INSERT INTO temp.dedup_completed_directories(directory_id,parent_directory_id) "
      "SELECT directory.id,directory.parent_directory_id "
      "FROM temp.dedup_directory_completion_page AS page "
      "CROSS JOIN scan_discovery_dirs AS directory "
      "WHERE directory.id=page.directory_id AND directory.session_id=? "
      "AND directory.state=2 AND directory.error<>? "
      "AND directory.pending_file_jobs=0 AND NOT EXISTS("
      "SELECT 1 FROM scan_discovery_dirs AS child "
      "WHERE child.parent_directory_id=directory.id AND child.state<3)"));
    eligible.bindValue(0, sessionId);
    eligible.bindValue(1, directoryTraversalRetryPendingMarker());
    if (!eligible.exec())
    {
      fail(eligible, errorMessage);
      return std::nullopt;
    }
    const qint64 completedRows = qMax<qint64>(0, eligible.numRowsAffected());
    result.directoriesCompleted += completedRows;

    // A failed walk waiting for its automatic retry becomes leasable again at
    // the point it would otherwise complete: no file job of its own is still
    // in flight (file completion only accounts rows in state 1 or 2) and every
    // child it published has settled.  Its next lease re-proves the path, so
    // a directory deleted in the meantime is retired there without an issue.
    // It is neither completed nor rejected, and its parent is not woken.
    QSqlQuery retry(database);
    retry.prepare(QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=0,lease_token=NULL,error='',pending_file_jobs=0 "
      "WHERE session_id=? AND state=2 AND error=? AND pending_file_jobs=0 "
      "AND id IN(SELECT directory_id FROM temp.dedup_directory_completion_page) "
      "AND NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
      "WHERE child.parent_directory_id=scan_discovery_dirs.id AND child.state<3)"));
    retry.bindValue(0, sessionId);
    retry.bindValue(1, directoryTraversalRetryPendingMarker());
    if (!retry.exec())
    {
      fail(retry, errorMessage);
      return std::nullopt;
    }
    result.directoriesRequeuedForTraversalRetry += qMax<qint64>(0, retry.numRowsAffected());

    // Keep the scope breakdown bounded by the completion page.  In
    // particular, do not derive this from progress(), whose aggregate query
    // would revisit the entire frontier after every small validation commit.
    // A partial-enumeration attention reason is retained on the directory
    // row while it moves from state=2 to state=3, so it belongs in the
    // rejected delta even though the directory is safely terminalized.
    QSqlQuery scopeDeltas(database);
    scopeDeltas.prepare(QStringLiteral(
      "SELECT directory.scope_ordinal,"
      "SUM(CASE WHEN directory.error='' THEN 1 ELSE 0 END),"
      "SUM(CASE WHEN directory.error<>'' THEN 1 ELSE 0 END) "
      "FROM temp.dedup_completed_directories AS completed "
      "CROSS JOIN scan_discovery_dirs AS directory "
      "WHERE directory.id=completed.directory_id AND directory.session_id=? "
      "GROUP BY directory.scope_ordinal"));
    scopeDeltas.bindValue(0, sessionId);
    if (!scopeDeltas.exec())
    {
      fail(scopeDeltas, errorMessage);
      return std::nullopt;
    }
    while (scopeDeltas.next())
    {
      const int scopeOrdinal = scopeDeltas.value(0).toInt();
      const qint64 completed = qMax<qint64>(0, scopeDeltas.value(1).toLongLong());
      const qint64 rejected = qMax<qint64>(0, scopeDeltas.value(2).toLongLong());
      if (completed > 0)
      {
        result.directoriesCompletedByScope[scopeOrdinal] += completed;
      }
      if (rejected > 0)
      {
        result.directoriesRejectedByScope[scopeOrdinal] += rejected;
      }
    }
    if (scopeDeltas.lastError().isValid())
    {
      fail(scopeDeltas, errorMessage);
      return std::nullopt;
    }

    QSqlQuery complete(database);
    complete.prepare(QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=3 "
      "WHERE session_id=? AND state=2 AND id IN("
      "SELECT directory_id FROM temp.dedup_completed_directories)"));
    complete.bindValue(0, sessionId);
    if (!complete.exec() || complete.numRowsAffected() != completedRows)
    {
      fail(
        complete.lastError().text().isEmpty()
          ? QStringLiteral("The bounded directory-completion frontier changed unexpectedly.")
          : complete.lastError().text(),
        errorMessage);
      return std::nullopt;
    }

    QSqlQuery cleanCompleted(database);
    cleanCompleted.prepare(QStringLiteral(
      "SELECT completed.directory_id FROM temp.dedup_completed_directories AS completed "
      "CROSS JOIN scan_discovery_dirs AS directory "
      "WHERE directory.id=completed.directory_id AND directory.session_id=? "
      "AND directory.state=3 AND directory.error=''"));
    cleanCompleted.bindValue(0, sessionId);
    if (!cleanCompleted.exec())
    {
      fail(cleanCompleted, errorMessage);
      return std::nullopt;
    }
    while (cleanCompleted.next())
      result.completedDirectoryIds.push_back(cleanCompleted.value(0).toLongLong());
    if (cleanCompleted.lastError().isValid())
    {
      fail(cleanCompleted, errorMessage);
      return std::nullopt;
    }
    cleanCompleted.finish();

    QSqlQuery removePage(database);
    removePage.prepare(QStringLiteral(
      "DELETE FROM scan_directory_completion_queue WHERE session_id=? AND directory_id IN("
      "SELECT directory_id FROM temp.dedup_directory_completion_page)"));
    removePage.bindValue(0, sessionId);
    if (!removePage.exec() || removePage.numRowsAffected() != pageRows)
    {
      fail(
        removePage.lastError().text().isEmpty()
          ? QStringLiteral("The durable directory-completion queue changed unexpectedly.")
          : removePage.lastError().text(),
        errorMessage);
      return std::nullopt;
    }

    QSqlQuery enqueueParents(database);
    enqueueParents.prepare(QStringLiteral(
      "INSERT OR IGNORE INTO scan_directory_completion_queue("
      "session_id,directory_id,queued_ms) "
      "SELECT parent.session_id,parent.id,? "
      "FROM temp.dedup_completed_directories AS completed "
      "CROSS JOIN scan_discovery_dirs AS parent "
      "WHERE parent.id=completed.parent_directory_id AND parent.session_id=? "
      "AND parent.state=2 AND parent.pending_file_jobs=0"));
    enqueueParents.bindValue(0, nowMs());
    enqueueParents.bindValue(1, sessionId);
    if (!enqueueParents.exec())
    {
      fail(enqueueParents, errorMessage);
      return std::nullopt;
    }
  }

  QSqlQuery remaining(database);
  remaining.prepare(QStringLiteral(
    "SELECT 1 FROM scan_directory_completion_queue WHERE session_id=? LIMIT 1"));
  remaining.bindValue(0, sessionId);
  if (!remaining.exec())
  {
    fail(remaining, errorMessage);
    return std::nullopt;
  }
  result.moreRemaining = remaining.next();
  return result;
}

bool enqueueDirectoryCompletionCandidate(
  QSqlDatabase& database,
  const qint64 sessionId,
  const qint64 directoryId,
  QString* errorMessage)
{
  QSqlQuery enqueue(database);
  enqueue.prepare(QStringLiteral(
    "INSERT OR IGNORE INTO scan_directory_completion_queue("
    "session_id,directory_id,queued_ms) "
    "SELECT session_id,id,? FROM scan_discovery_dirs "
    "WHERE session_id=? AND id=? AND state=2 AND pending_file_jobs=0"));
  enqueue.bindValue(0, nowMs());
  enqueue.bindValue(1, sessionId);
  enqueue.bindValue(2, directoryId);
  return enqueue.exec() ? true : fail(enqueue, errorMessage);
}

bool readUniqueCheckedReceipt(
  const QSqlDatabase& database,
  const qint64 sessionId,
  const int generation,
  CandidateMembershipCheckDelta* receipt,
  QString* errorMessage)
{
  if (receipt == nullptr || sessionId <= 0 || generation <= 0)
  {
    return fail(QStringLiteral("The unique checked receipt request is invalid."), errorMessage);
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT unique_checked_count,unique_checked_count_valid "
        "FROM scan_discovery_sessions "
        "WHERE id=? AND generation=? AND state<>6")))
  {
    return fail(query, errorMessage);
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, generation);
  if (!query.exec() || !query.next())
  {
    return fail(
      query.lastError().text().isEmpty()
        ? QStringLiteral("The unique checked receipt session was not found.")
        : query.lastError().text(),
      errorMessage);
  }
  receipt->uniqueCheckedCount = qMax<qint64>(0, query.value(0).toLongLong());
  receipt->uniqueCheckedCountValid = query.value(1).toBool();
  return true;
}

// Read the lease-time validation hints in one bounded primary-key lookup.
// The compact frontier has to be materialized first because its canonical
// path key is reconstructed from the directory and leaf columns.  Keeping
// this as a separate lookup also means full-path and compact rows share exactly
// the same membership semantics without re-querying once per candidate.
std::optional<QHash<QByteArray, CheckedGenerationLeaseHint>>
loadCheckedGenerationLeaseHints(
  QSqlDatabase& database,
  const qint64 sessionId,
  const std::optional<int> planGeneration,
  const QVector<QByteArray>& pathKeys,
  QString* errorMessage)
{
  QHash<QByteArray, CheckedGenerationLeaseHint> result;
  if (pathKeys.isEmpty())
  {
    return result;
  }

  QVector<QByteArray> uniquePathKeys;
  uniquePathKeys.reserve(pathKeys.size());
  QSet<QByteArray> seen;
  seen.reserve(pathKeys.size());
  for (const QByteArray& pathKey : pathKeys)
  {
    if (pathKey.isEmpty())
    {
      fail(QStringLiteral("A leased candidate has an empty path key."), errorMessage);
      return std::nullopt;
    }
    if (!seen.contains(pathKey))
    {
      seen.insert(pathKey);
      uniquePathKeys.push_back(pathKey);
    }
  }

  // Do not put one host parameter per candidate in the SELECT.  SQLite builds
  // with the historical 999-variable limit would reject a full 4,096-row
  // journal lease even though every lookup is bounded.  A connection-local
  // keyset keeps the insert statements below at the normal 256-row batch cap
  // and lets the SELECT use one membership primary-key seek per requested key.
  QSqlQuery scratch(database);
  if (!scratch.exec(QStringLiteral(
        "CREATE TEMP TABLE IF NOT EXISTS dedup_lease_membership_keys("
        "prefix_id INTEGER NOT NULL,"
        "leaf_hash BLOB NOT NULL CHECK(length(leaf_hash)=16),"
        "path_key BLOB NOT NULL CHECK(length(path_key)>0),"
        "PRIMARY KEY(prefix_id,leaf_hash)) WITHOUT ROWID")))
  {
    fail(scratch.lastError().text(), errorMessage);
    return std::nullopt;
  }
  if (!scratch.exec(QStringLiteral("DELETE FROM temp.dedup_lease_membership_keys")))
  {
    fail(scratch.lastError().text(), errorMessage);
    return std::nullopt;
  }

  MembershipPrefixCache prefixCache;
  struct ResolvedLeaseKey final
  {
    qint64 prefixId = 0;
    QByteArray leafHash;
    QByteArray pathKey;
  };
  QVector<ResolvedLeaseKey> resolvedKeys;
  resolvedKeys.reserve(uniquePathKeys.size());
  for (const QByteArray& pathKey : uniquePathKeys)
  {
    const CompactMembershipKeyParts parts =
      DurableScanState::compactMembershipKeyParts(pathKey);
    const std::optional<qint64> prefixId =
      lookupMembershipPrefixId(database, sessionId, parts.dirKey, prefixCache, errorMessage);
    if (!prefixId.has_value())
    {
      return std::nullopt;
    }
    if (*prefixId <= 0)
    {
      continue;
    }
    resolvedKeys.push_back(ResolvedLeaseKey{*prefixId, parts.leafHash, pathKey});
  }
  if (resolvedKeys.isEmpty())
  {
    return result;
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
      values.push_back(QStringLiteral("(?,?,?)"));
    }
    QSqlQuery insert(database);
    if (!insert.prepare(
          QStringLiteral(
            "INSERT OR IGNORE INTO temp.dedup_lease_membership_keys("
            "prefix_id,leaf_hash,path_key) VALUES")
          + values.join(QLatin1Char(','))))
    {
      fail(insert, errorMessage);
      return std::nullopt;
    }
    int bindIndex = 0;
    for (qsizetype index = 0; index < count; ++index)
    {
      const ResolvedLeaseKey& entry = resolvedKeys.at(offset + index);
      insert.bindValue(bindIndex++, entry.prefixId);
      insert.bindValue(bindIndex++, entry.leafHash);
      insert.bindValue(bindIndex++, entry.pathKey);
    }
    if (!insert.exec())
    {
      fail(insert, errorMessage);
      return std::nullopt;
    }
  }

  QString sql = QStringLiteral(
                  "SELECT requested.path_key,membership.checked_generation "
                  "FROM temp.dedup_lease_membership_keys AS requested "
                  "CROSS JOIN scan_discovery_candidate_membership AS membership "
                  "WHERE membership.session_id=? "
                  "AND membership.prefix_id=requested.prefix_id "
                  "AND membership.leaf_hash=requested.leaf_hash");
  if (planGeneration.has_value())
  {
    sql += QStringLiteral(" AND membership.plan_generation=?");
  }
  else
  {
    // File leases do not carry a plan identity in their public API.  Resolve
    // the current session generation once inside the same bounded statement;
    // the membership probe still seeks the (session_id,prefix_id,leaf_hash) PK.
    sql += QStringLiteral(
      " AND membership.plan_generation=(SELECT generation "
      "FROM scan_discovery_sessions WHERE id=?)");
  }

  QSqlQuery query(database);
  if (!query.prepare(sql))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  int bindIndex = 0;
  query.bindValue(bindIndex++, sessionId);
  query.bindValue(bindIndex++, planGeneration.has_value() ? planGeneration.value() : sessionId);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  while (query.next())
  {
    const QByteArray pathKey = query.value(0).toByteArray();
    const int checkedGeneration = query.value(1).toInt();
    if (pathKey.isEmpty() || checkedGeneration < 0)
    {
      fail(QStringLiteral("The candidate membership hint is malformed."), errorMessage);
      return std::nullopt;
    }
    result.insert(
      pathKey,
      CheckedGenerationLeaseHint{.checkedGeneration = checkedGeneration, .known = true});
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return result;
}

// Upsert sorted, de-duplicated path keys into the exact-total membership
// ledger. The ledger can retain millions of rows from older sessions, so the
// keys stay sorted to give SQLite a locally ordered leaf walk.  Like discovery
// publication, use one reused single-row statement: a multi-row VALUES page
// would make Qt's `?` -> `:N` rewrite parse quadratically (see
// insertDiscoveryFileRows).
bool upsertDiscoveryCandidateMembershipKeys(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int planGeneration,
  const QVector<QByteArray>& orderedKeys,
  qint64* changedCount,
  QString* errorMessage,
  const std::optional<int> checkedGeneration)
{
  *changedCount = 0;
  if (orderedKeys.isEmpty())
  {
    return true;
  }
  QSqlQuery membership(database);
  const QString sql = checkedGeneration.has_value()
    ? QStringLiteral(
        "INSERT INTO scan_discovery_candidate_membership("
        "session_id,prefix_id,leaf_hash,plan_generation,checked_generation) "
        "VALUES(?,?,?,?,?) "
        "ON CONFLICT(session_id,prefix_id,leaf_hash) DO UPDATE SET "
        "plan_generation=excluded.plan_generation,"
        "checked_generation=excluded.checked_generation "
        "WHERE scan_discovery_candidate_membership.plan_generation<>excluded.plan_generation "
        "OR scan_discovery_candidate_membership.checked_generation<>excluded.checked_generation")
    : QStringLiteral(
        "INSERT INTO scan_discovery_candidate_membership("
        "session_id,prefix_id,leaf_hash,plan_generation) VALUES(?,?,?,?)"
        " ON CONFLICT(session_id,prefix_id,leaf_hash) DO UPDATE SET "
        "plan_generation=excluded.plan_generation,"
        "checked_generation=CASE WHEN "
        "scan_discovery_candidate_membership.plan_generation="
        "excluded.plan_generation THEN scan_discovery_candidate_membership.checked_generation "
        "ELSE 0 END "
        "WHERE scan_discovery_candidate_membership.plan_generation<>"
        "excluded.plan_generation");
  if (!membership.prepare(sql))
  {
    return fail(membership, errorMessage);
  }
  membership.bindValue(0, sessionId);
  membership.bindValue(3, planGeneration);
  if (checkedGeneration.has_value())
  {
    membership.bindValue(4, *checkedGeneration);
  }
  MembershipPrefixCache prefixCache;
  qint64 changed = 0;
  for (const QByteArray& pathKey : orderedKeys)
  {
    const CompactMembershipKeyParts parts =
      DurableScanState::compactMembershipKeyParts(pathKey);
    const std::optional<qint64> prefixId =
      ensureMembershipPrefixId(database, sessionId, parts.dirKey, prefixCache, errorMessage);
    if (!prefixId.has_value())
    {
      return false;
    }
    membership.bindValue(1, *prefixId);
    membership.bindValue(2, parts.leafHash);
    if (!membership.exec())
    {
      return fail(membership, errorMessage);
    }
    changed += (std::max<qint64>)(0, membership.numRowsAffected());
  }
  *changedCount = changed;
  return true;
}

bool registerDiscoveryCandidatePathKeysInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<QByteArray>& pathKeys,
  qint64* insertedCount,
  QString* errorMessage)
{
  if (insertedCount != nullptr)
  {
    *insertedCount = 0;
  }
  if (sessionId <= 0)
  {
    return fail(QStringLiteral("The discovery candidate session is invalid."), errorMessage);
  }
  QVector<QByteArray> orderedKeys = pathKeys;
  for (const QByteArray& key : std::as_const(orderedKeys))
  {
    if (key.isEmpty())
    {
      return fail(QStringLiteral("A journal candidate has an empty path key."), errorMessage);
    }
  }
  std::ranges::sort(orderedKeys);
  orderedKeys.erase(std::unique(orderedKeys.begin(), orderedKeys.end()), orderedKeys.end());
  QSqlQuery planState(database);
  if (!planState.prepare(QStringLiteral(
        "SELECT candidate_plan_state,generation FROM scan_discovery_sessions "
        "WHERE id=? AND state<>6")))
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
  if (planGeneration <= 0)
  {
    return fail(QStringLiteral("The discovery candidate generation is invalid."), errorMessage);
  }
  planState.finish();
  qint64 inserted = 0;
  if (!upsertDiscoveryCandidateMembershipKeys(
        database, sessionId, planGeneration, orderedKeys, &inserted, errorMessage))
  {
    return false;
  }
  if (planWasClosed && inserted > 0)
  {
    // A closed plan is a fenced snapshot.  Replaying the same path keys is
    // harmless (INSERT OR IGNORE inserts zero rows), but admitting a new key
    // would silently reopen an exact plan without a new discovery generation.
    // The caller owns the surrounding transaction and will roll it back,
    // leaving the key available to the next authoritative session.
    return fail(
      QStringLiteral("The closed discovery candidate plan cannot admit new paths."),
      errorMessage);
  }
  if (!updateCandidatePlanAfterPathDelta(database, sessionId, inserted, 0, errorMessage))
  {
    return false;
  }
  if (insertedCount != nullptr)
  {
    *insertedCount = inserted;
  }
  return true;
}

bool invalidateDiscoveryCandidatePlanInTransaction(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "UPDATE scan_discovery_sessions SET candidate_plan_state = 2, "
        "candidate_count_valid = 0, discovered_candidates = 0, "
        "unique_checked_count = 0, unique_checked_count_valid = 0, updated_ms = ? "
        "WHERE id = ? AND state <> 6")))
  {
    return fail(query, errorMessage);
  }
  query.bindValue(0, nowMs());
  query.bindValue(1, sessionId);
  if (!query.exec() || query.numRowsAffected() != 1)
  {
    return fail(
      query.lastError().text().isEmpty()
        ? QStringLiteral("The discovery session disappeared while invalidating its plan.")
        : query.lastError().text(),
      errorMessage);
  }
  // Keep the old membership rows until a bounded post-run maintenance pass can
  // retire them.  Clearing an entire multi-million-row ledger here would turn
  // a scope/media/exclusion change into an unbounded writer transaction.  The
  // invalid count bit makes the retained rows non-authoritative; a fresh
  // session is required before an exact plan can be claimed again.
  return true;
}

qint64 saturatingMultiplyNonNegative(const qint64 left, const qint64 right) noexcept
{
  const qint64 boundedLeft = std::max<qint64>(0, left);
  const qint64 boundedRight = std::max<qint64>(0, right);
  if (boundedLeft == 0 || boundedRight == 0)
  {
    return 0;
  }
  return boundedLeft > std::numeric_limits<qint64>::max() / boundedRight
           ? std::numeric_limits<qint64>::max()
           : boundedLeft * boundedRight;
}

std::optional<QVector<qint64>> decodePreparedStageRunFileIds(
  const QByteArray& encoded,
  QString* errorMessage)
{
  // A positive qint64 needs at most 19 decimal digits; one separator per
  // entry gives a conservative 21-byte budget per bounded ID.  Reject an
  // oversized persisted blob before split() allocates a potentially hostile
  // amount of memory.
  constexpr qsizetype kMaximumPreparedFileIdBlobBytes =
    static_cast<qsizetype>(kMaximumPendingDiscoveryFiles) * 21;
  if (encoded.isEmpty())
  {
    fail(QStringLiteral("The persisted Prepared stage-run marker has no leased file IDs."), errorMessage);
    return std::nullopt;
  }
  if (encoded.size() > kMaximumPreparedFileIdBlobBytes)
  {
    fail(QStringLiteral("The persisted Prepared stage-run marker has an oversized file-ID blob."), errorMessage);
    return std::nullopt;
  }
  const auto fields = encoded.split(',');
  if (fields.isEmpty() || fields.size() > kMaximumPendingDiscoveryFiles)
  {
    fail(QStringLiteral("The persisted Prepared stage-run marker exceeds the bounded file-lease limit."), errorMessage);
    return std::nullopt;
  }
  QVector<qint64> fileIds;
  fileIds.reserve(fields.size());
  qint64 previous = 0;
  for (const QByteArray& field : fields)
  {
    bool ok = false;
    const qint64 id = field.toLongLong(&ok);
    if (!ok || id <= 0 || (!fileIds.isEmpty() && id <= previous))
    {
      fail(QStringLiteral("The persisted Prepared stage-run marker has a non-canonical file-ID blob."), errorMessage);
      return std::nullopt;
    }
    fileIds.push_back(id);
    previous = id;
  }
  return fileIds;
}

bool validatePreparedStageRunOwner(
  const PreparedStageRunMarkerOwner& owner,
  const qint64 sessionId,
  QString* errorMessage)
{
  if (owner.scanRunId <= 0 || owner.sessionId <= 0 || owner.generation <= 0
      || owner.leaseRunId <= 0 || owner.leaseToken.isEmpty()
      || owner.sessionId != sessionId)
  {
    return fail(
      QStringLiteral("The Prepared stage-run marker owner identity is invalid."), errorMessage);
  }
  return true;
}

bool markPreparedStageRunInTransaction(
  QSqlDatabase& database,
  const PreparedStageRunMarkerOwner& owner,
  const QVector<qint64>& leasedFileIds,
  const qint64 expectedSessionId,
  QString* errorMessage)
{
  if (!validatePreparedStageRunOwner(owner, expectedSessionId, errorMessage))
  {
    return false;
  }
  const auto normalized = normalizePreparedStageRunFileIds(leasedFileIds, errorMessage);
  if (!normalized.has_value())
  {
    return false;
  }

  QSqlQuery existing(database);
  if (!existing.prepare(QStringLiteral(
        "SELECT session_id,generation,lease_run_id,lease_token,leased_file_ids,created_ms "
        "FROM scan_prepared_stage_run_markers WHERE scan_run_id=?")))
  {
    return fail(existing, errorMessage);
  }
  existing.bindValue(0, owner.scanRunId);
  if (!existing.exec())
  {
    return fail(existing, errorMessage);
  }

  QVector<qint64> allFileIds = *normalized;
  QVector<qint64> persistedFileIds;
  bool markerExists = false;
  qint64 createdMs = 0;
  if (existing.next())
  {
    markerExists = true;
    if (existing.value(0).toLongLong() != owner.sessionId
        || existing.value(1).toInt() != owner.generation
        || existing.value(2).toLongLong() != owner.leaseRunId
        || existing.value(3).toByteArray() != owner.leaseToken)
    {
      return fail(
        QStringLiteral("The Prepared stage-run marker is owned by another lease."), errorMessage);
    }
    const auto persisted = decodePreparedStageRunFileIds(
      existing.value(4).toByteArray(), errorMessage);
    if (!persisted.has_value())
    {
      return false;
    }
    persistedFileIds = *persisted;
    allFileIds += persistedFileIds;
    std::sort(allFileIds.begin(), allFileIds.end());
    allFileIds.erase(std::unique(allFileIds.begin(), allFileIds.end()), allFileIds.end());
    if (allFileIds.size() > kMaximumPendingDiscoveryFiles)
    {
      return fail(
        QStringLiteral("A Prepared stage-run marker exceeds the bounded file-lease limit."),
        errorMessage);
    }
    createdMs = existing.value(5).toLongLong();
    if (createdMs < 0)
    {
      return fail(QStringLiteral("The persisted Prepared stage-run marker is malformed."), errorMessage);
    }
  }
  if (existing.lastError().isValid())
  {
    return fail(existing, errorMessage);
  }

  QVector<qint64> newlyAddedIds;
  newlyAddedIds.reserve(normalized->size());
  for (const qint64 id : std::as_const(*normalized))
  {
    if (!markerExists
        || !std::binary_search(persistedFileIds.cbegin(), persistedFileIds.cend(), id))
    {
      newlyAddedIds.push_back(id);
    }
  }
  // For an existing marker, only the newly appended page must still be state=1;
  // IDs from an earlier page may already have been published or returned while
  // the marker remains the recovery owner for the whole staged run.
  if (!newlyAddedIds.isEmpty()
      && !verifyPreparedStageRunLeasedIds(
           database, owner.sessionId, newlyAddedIds, errorMessage))
  {
    return false;
  }

  const qint64 timestamp = qMax(nowMs(), createdMs);
  if (markerExists)
  {
    QSqlQuery update(database);
    if (!update.prepare(QStringLiteral(
          "UPDATE scan_prepared_stage_run_markers SET leased_file_ids=?,updated_ms=? "
          "WHERE scan_run_id=? AND session_id=? AND generation=? AND lease_run_id=? "
          "AND lease_token=?")))
    {
      return fail(update, errorMessage);
    }
    update.bindValue(0, encodePreparedStageRunFileIds(allFileIds));
    update.bindValue(1, timestamp);
    update.bindValue(2, owner.scanRunId);
    update.bindValue(3, owner.sessionId);
    update.bindValue(4, owner.generation);
    update.bindValue(5, owner.leaseRunId);
    update.bindValue(6, owner.leaseToken);
    if (!update.exec() || update.numRowsAffected() != 1)
    {
      return fail(update, errorMessage);
    }
    return true;
  }

  QSqlQuery insert(database);
  if (!insert.prepare(QStringLiteral(
        "INSERT INTO scan_prepared_stage_run_markers("
        "scan_run_id,session_id,generation,lease_run_id,lease_token,leased_file_ids,created_ms,updated_ms) "
        "VALUES(?,?,?,?,?,?,?,?)")))
  {
    return fail(insert, errorMessage);
  }
  insert.bindValue(0, owner.scanRunId);
  insert.bindValue(1, owner.sessionId);
  insert.bindValue(2, owner.generation);
  insert.bindValue(3, owner.leaseRunId);
  insert.bindValue(4, owner.leaseToken);
  insert.bindValue(5, encodePreparedStageRunFileIds(allFileIds));
  insert.bindValue(6, timestamp);
  insert.bindValue(7, timestamp);
  if (!insert.exec())
  {
    return fail(insert, errorMessage);
  }
  return true;
}

// A directory that was deleted, moved away, or replaced is no longer the one
// the archive describes.  Drop every archived issue for the path (any
// category) and the cached files indexed beneath it.  The scope root itself is
// never dropped here: an unavailable root is a scope-level condition.
bool dropVanishedDirectoryStateInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int scopeOrdinal,
  const QString& relativePath,
  const QByteArray& relativePathKey,
  QString* errorMessage)
{
  if (relativePath.isEmpty() || relativePathKey.isEmpty())
  {
    return fail(
      QStringLiteral("A scan location root cannot be dropped as a vanished directory."),
      errorMessage);
  }
  QSqlQuery scope(database);
  scope.prepare(QStringLiteral(
    "SELECT path_key, locator FROM scan_discovery_scopes "
    "WHERE session_id=? AND scope_kind=0 AND ordinal=?"));
  scope.bindValue(0, sessionId);
  scope.bindValue(1, scopeOrdinal);
  if (!scope.exec() || !scope.next())
  {
    return fail(
      scope.lastError().text().isEmpty()
        ? QStringLiteral("The vanished directory's scan location was not found.")
        : scope.lastError().text(),
      errorMessage);
  }
  const QByteArray scopePathKey = scope.value(0).toByteArray();
  const QString directoryLocator = joinedDirectoryLocator(scope.value(1).toString(), relativePath);
  scope.finish();
  QSqlQuery issues(database);
  issues.prepare(QStringLiteral(
    "DELETE FROM scan_directory_issues "
    "WHERE session_id=? AND scope_path_key=? AND directory_path_key=?"));
  issues.bindValue(0, sessionId);
  issues.bindValue(1, scopePathKey);
  issues.bindValue(2, relativePathKey);
  if (!issues.exec())
  {
    return fail(issues, errorMessage);
  }
  // A locator the canonical key cannot represent has no key-indexed cache
  // rows; the session's stale-row finalization still covers it.
  if (
    dedup::parseWindowsAbsoluteLocator(QStringView(directoryLocator))
    && !pruneCachedLocatorInTransaction(database, directoryLocator))
  {
    return fail(
      QStringLiteral("Cached files beneath a vanished directory could not be removed."),
      errorMessage);
  }
  return true;
}

namespace {

bool verifyMembershipCheckSessionInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  QString* errorMessage)
{
  if (!verifyJournalCandidatePlanIdentity(database, sessionId, expectedIdentity, errorMessage))
  {
    return false;
  }
  QSqlQuery session(database);
  if (!session.prepare(QStringLiteral(
        "SELECT generation FROM scan_discovery_sessions WHERE id=? AND state NOT IN (5,6)")))
  {
    return fail(session.lastError().text(), errorMessage);
  }
  session.bindValue(0, sessionId);
  if (!session.exec() || !session.next())
  {
    return fail(
      session.lastError().text().isEmpty()
        ? QStringLiteral("The membership-check session was not found.")
        : session.lastError().text(),
      errorMessage);
  }
  if (session.value(0).toInt() != expectedIdentity.generation)
  {
    return fail(QStringLiteral("The membership-check plan identity is stale."), errorMessage);
  }
  session.finish();
  return true;
}

bool applyOwnedCandidateMembershipUpdatesInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  const QVector<MembershipGcKey>& sortedOwnedKeysToMark,
  qint64* durableDeltaOut,
  QString* errorMessage)
{
  qint64 durableDelta = 0;
  if (!sortedOwnedKeysToMark.isEmpty())
  {
    // Keep the prepared per-key PK UPDATE loop in (prefix_id, leaf_hash) order:
    // UPDATE ... FROM temp table measured ~4x slower on this WITHOUT ROWID table.
    QSqlQuery mark(database);
    if (!mark.prepare(QStringLiteral(
          "UPDATE scan_discovery_candidate_membership SET checked_generation=? "
          "WHERE session_id=? AND prefix_id=? AND leaf_hash=? "
          "AND plan_generation=? AND checked_generation<>?")))
    {
      return fail(mark.lastError().text(), errorMessage);
    }
    mark.bindValue(0, expectedIdentity.generation);
    mark.bindValue(1, sessionId);
    mark.bindValue(4, expectedIdentity.generation);
    mark.bindValue(5, expectedIdentity.generation);
    for (const MembershipGcKey& key : sortedOwnedKeysToMark)
    {
      mark.bindValue(2, key.prefixId);
      mark.bindValue(3, key.leafHash);
      if (!mark.exec())
      {
        return fail(mark.lastError().text(), errorMessage);
      }
      durableDelta += (std::max<qint64>)(0, mark.numRowsAffected());
    }
    if (durableDelta > 0)
    {
      QSqlQuery counter(database);
      if (!counter.prepare(QStringLiteral(
            "UPDATE scan_discovery_sessions SET unique_checked_count=CASE "
            "WHEN unique_checked_count > 9223372036854775807 - ? "
            "THEN 9223372036854775807 ELSE unique_checked_count + ? END, "
            "updated_ms=? WHERE id=? AND generation=? AND state NOT IN (5,6)")))
      {
        return fail(counter.lastError().text(), errorMessage);
      }
      counter.bindValue(0, durableDelta);
      counter.bindValue(1, durableDelta);
      counter.bindValue(2, nowMs());
      counter.bindValue(3, sessionId);
      counter.bindValue(4, expectedIdentity.generation);
      if (!counter.exec() || counter.numRowsAffected() != 1)
      {
        return fail(
          counter.lastError().text().isEmpty()
            ? QStringLiteral("The unique checked counter could not be updated.")
            : counter.lastError().text(),
          errorMessage);
      }
    }
  }
  if (durableDeltaOut != nullptr)
  {
    *durableDeltaOut = durableDelta;
  }
  return true;
}

}  // namespace

bool markOwnedCandidateMembershipsCheckedInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  const QVector<MembershipGcKey>& sortedOwnedKeysToMark,
  qint64* newlyCheckedCount,
  QString* errorMessage)
{
  if (newlyCheckedCount != nullptr)
  {
    *newlyCheckedCount = 0;
  }
  if (sessionId <= 0 || expectedIdentity.generation <= 0
      || expectedIdentity.configurationDigest.size() != 32
      || sortedOwnedKeysToMark.size() > kMaximumCandidateMembershipCheckKeys)
  {
    return fail(QStringLiteral("The membership-check request is invalid."), errorMessage);
  }
  if (!verifyMembershipCheckSessionInTransaction(database, sessionId, expectedIdentity, errorMessage))
  {
    return false;
  }
  return applyOwnedCandidateMembershipUpdatesInTransaction(
    database, sessionId, expectedIdentity, sortedOwnedKeysToMark, newlyCheckedCount, errorMessage);
}

}  // namespace durable_scan_internal

bool DurableScanState::markCandidateMembershipsCheckedInTransaction(
  QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  const QVector<QByteArray>& pathKeys,
  qint64* newlyCheckedCount,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (newlyCheckedCount != nullptr)
  {
    *newlyCheckedCount = 0;
  }
  if (sessionId <= 0 || expectedIdentity.generation <= 0
      || expectedIdentity.configurationDigest.size() != 32
      || pathKeys.size() > kMaximumCandidateMembershipCheckKeys)
  {
    return fail(QStringLiteral("The membership-check request is invalid."), errorMessage);
  }

  QSet<QByteArray> uniqueKeys;
  uniqueKeys.reserve(pathKeys.size());
  for (const QByteArray& pathKey : pathKeys)
  {
    if (pathKey.isEmpty())
    {
      return fail(QStringLiteral("A membership-check path key is empty."), errorMessage);
    }
    uniqueKeys.insert(pathKey);
  }

  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const auto failMark = [&](const QString& message) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(message, errorMessage);
  };

  if (!verifyMembershipCheckSessionInTransaction(database, sessionId, expectedIdentity, errorMessage))
  {
    if (manageTransaction)
    {
      database.rollback();
    }
    return false;
  }

  qint64 durableDelta = 0;
  if (!uniqueKeys.isEmpty())
  {
    MembershipPrefixCache prefixCache;
    QVector<MembershipGcKey> resolvedKeys;
    resolvedKeys.reserve(uniqueKeys.size());
    for (const QByteArray& pathKey : std::as_const(uniqueKeys))
    {
      const CompactMembershipKeyParts parts =
        DurableScanState::compactMembershipKeyParts(pathKey);
      QString lookupError;
      const std::optional<qint64> prefixId = lookupMembershipPrefixId(
        database, sessionId, parts.dirKey, prefixCache, &lookupError);
      if (!prefixId.has_value())
      {
        return failMark(
          lookupError.isEmpty() ? QStringLiteral("Membership prefix lookup failed.") : lookupError);
      }
      if (*prefixId <= 0)
      {
        return failMark(QStringLiteral("A membership-check path is not owned by the current plan."));
      }
      resolvedKeys.push_back(MembershipGcKey{*prefixId, parts.leafHash});
    }

    QSqlQuery scratch(database);
    if (!scratch.exec(QStringLiteral(
          "CREATE TEMP TABLE IF NOT EXISTS dedup_membership_check_keys("
          "prefix_id INTEGER NOT NULL,"
          "leaf_hash BLOB NOT NULL CHECK(length(leaf_hash)=16),"
          "PRIMARY KEY(prefix_id,leaf_hash)) WITHOUT ROWID")))
    {
      return failMark(scratch.lastError().text());
    }
    if (!scratch.exec(QStringLiteral("DELETE FROM temp.dedup_membership_check_keys")))
    {
      return failMark(scratch.lastError().text());
    }
    for (qsizetype offset = 0; offset < resolvedKeys.size(); offset += kDiscoveryFileCommitBatchSize)
    {
      const qsizetype count = (std::min<qsizetype>)(
        kDiscoveryFileCommitBatchSize, resolvedKeys.size() - offset);
      QStringList values;
      values.reserve(count);
      for (qsizetype index = 0; index < count; ++index)
      {
        values.push_back(QStringLiteral("(?,?)"));
      }
      QSqlQuery insert(database);
      if (!insert.prepare(
            QStringLiteral("INSERT OR IGNORE INTO temp.dedup_membership_check_keys("
                           "prefix_id,leaf_hash) VALUES")
            + values.join(QLatin1Char(','))))
      {
        return failMark(insert.lastError().text());
      }
      int bindIndex = 0;
      for (qsizetype index = 0; index < count; ++index)
      {
        const MembershipGcKey& key = resolvedKeys.at(offset + index);
        insert.bindValue(bindIndex++, key.prefixId);
        insert.bindValue(bindIndex++, key.leafHash);
      }
      if (!insert.exec())
      {
        return failMark(insert.lastError().text());
      }
    }

    QSqlQuery owned(database);
    if (!owned.prepare(QStringLiteral(
          "SELECT requested.prefix_id, requested.leaf_hash, membership.checked_generation "
          "FROM temp.dedup_membership_check_keys AS requested "
          "CROSS JOIN scan_discovery_candidate_membership AS membership "
          "WHERE membership.session_id=? AND membership.prefix_id=requested.prefix_id "
          "AND membership.leaf_hash=requested.leaf_hash AND membership.plan_generation=? "
          "ORDER BY requested.prefix_id, requested.leaf_hash")))
    {
      return failMark(owned.lastError().text());
    }
    owned.bindValue(0, sessionId);
    owned.bindValue(1, expectedIdentity.generation);
    if (!owned.exec())
    {
      return failMark(owned.lastError().text());
    }
    qint64 ownedCount = 0;
    QVector<MembershipGcKey> sortedUncheckedKeys;
    sortedUncheckedKeys.reserve(resolvedKeys.size());
    while (owned.next())
    {
      ++ownedCount;
      if (owned.value(2).toInt() != expectedIdentity.generation)
      {
        sortedUncheckedKeys.push_back(
          MembershipGcKey{owned.value(0).toLongLong(), owned.value(1).toByteArray()});
      }
    }
    if (owned.lastError().isValid())
    {
      return failMark(owned.lastError().text());
    }
    if (ownedCount != resolvedKeys.size())
    {
      return failMark(
        QStringLiteral("A membership-check path is not owned by the current plan."));
    }

    QString updateError;
    if (!applyOwnedCandidateMembershipUpdatesInTransaction(
          database, sessionId, expectedIdentity, sortedUncheckedKeys, &durableDelta, &updateError))
    {
      return failMark(updateError);
    }
  }

  if (manageTransaction && !database.commit())
  {
    if (newlyCheckedCount != nullptr)
    {
      *newlyCheckedCount = 0;
    }
    return rollback(database, database.lastError().text(), errorMessage);
  }
  if (newlyCheckedCount != nullptr && manageTransaction)
  {
    // The transaction is durable only after commit succeeds.
    // Keep the public result equal to the bounded transaction delta without
    // opening another aggregate query. The marker update above is already
    // committed at this point.
    *newlyCheckedCount = durableDelta;
  }
  else if (newlyCheckedCount != nullptr)
  {
    // The caller owns the surrounding transaction and must publish this
    // delta only after that outer transaction commits.
    *newlyCheckedCount = durableDelta;
  }
  return true;
}

bool DurableScanState::recoverInterruptedWork(QSqlDatabase& database, QString* errorMessage)
{
  if (!database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  QSqlQuery query(database);
  const auto logRecoverySql = [](
                              const QString& statement,
                              const qint64 sessionId,
                              const qint64 rows,
                              const qint64 durationNs) {
    qCInfo(durableScanStateLog).noquote()
      << QStringLiteral(
           "{\"event\":\"durable_recovery_sql\",\"statement\":\"%1\","
           "\"session_id\":%2,\"rows\":%3,\"duration_ns\":%4}")
           .arg(statement)
           .arg(sessionId)
           .arg(rows)
           .arg(durationNs);
  };
  QVector<qint64> recoverySessionIds;
  QElapsedTimer sessionEnumerationTimer;
  sessionEnumerationTimer.start();
  QSqlQuery recoverySessions(database);
  if (!recoverySessions.exec(
        QStringLiteral("SELECT id FROM scan_discovery_sessions ORDER BY id")))
  {
    return rollback(database, recoverySessions, errorMessage);
  }
  while (recoverySessions.next())
  {
    const qint64 sessionId = recoverySessions.value(0).toLongLong();
    if (sessionId <= 0)
    {
      return rollback(
        database,
        QStringLiteral("Recovery encountered an invalid discovery session identifier."),
        errorMessage);
    }
    recoverySessionIds.push_back(sessionId);
  }
  if (recoverySessions.lastError().isValid())
  {
    return rollback(database, recoverySessions, errorMessage);
  }
  recoverySessions.finish();
  logRecoverySql(
    QStringLiteral("enumerate_sessions"),
    0,
    recoverySessionIds.size(),
    sessionEnumerationTimer.nsecsElapsed());
  struct InterruptedFallbackSession final
  {
    qint64 id = 0;
    int generation = 0;
    qint64 preservedCandidates = 0;
  };
  QVector<InterruptedFallbackSession> interruptedFallbackSessions;
  QHash<qint64, qsizetype> interruptedFallbackSessionIndexes;
  QElapsedTimer interruptedClassificationTimer;
  interruptedClassificationTimer.start();
  if (!query.exec(
        QStringLiteral(
          "SELECT DISTINCT session.id,session.generation "
          "FROM scan_discovery_sessions AS session "
          "JOIN scan_discovery_volumes AS volume ON volume.session_id=session.id "
          "WHERE session.state<>6 AND volume.journal_supported=0 AND volume.state=1 AND ")
        + interruptedNonJournalVolumePredicate(
          QStringLiteral("session"), QStringLiteral("volume"))
        + QStringLiteral(" ORDER BY session.id")))
  {
    return rollback(database, query, errorMessage);
  }
  while (query.next())
  {
    const qint64 sessionId = query.value(0).toLongLong();
    const int generation = query.value(1).toInt();
    if (sessionId <= 0 || generation <= 0 || generation == std::numeric_limits<int>::max())
    {
      return rollback(
        database,
        QStringLiteral("An interrupted fallback session has an invalid generation."),
        errorMessage);
    }
    interruptedFallbackSessionIndexes.insert(sessionId, interruptedFallbackSessions.size());
    interruptedFallbackSessions.push_back({sessionId, generation, 0});
  }
  if (query.lastError().isValid())
  {
    return rollback(database, query, errorMessage);
  }
  query.finish();
  logRecoverySql(
    QStringLiteral("classify_interrupted_fallbacks"),
    0,
    interruptedFallbackSessions.size(),
    interruptedClassificationTimer.nsecsElapsed());

  // The decision above is made once, before any recovery mutation.  A single
  // session generation is shared by every volume, so once one non-journal
  // volume proves admitted work, all of that session's state=1 non-journal
  // volumes must be rebuilt together.  Do not re-evaluate the frontier shape
  // after DELETE/INSERT changes the evidence: an exempt fresh root in a mixed
  // session must not be left in the old generation when the session advances.
  QStringList interruptedSessionIds;
  interruptedSessionIds.reserve(interruptedFallbackSessions.size());
  for (const InterruptedFallbackSession& session :
       std::as_const(interruptedFallbackSessions))
  {
    interruptedSessionIds.push_back(QString::number(session.id));
  }
  const QString interruptedSessionIdList = interruptedSessionIds.isEmpty()
                                             ? QStringLiteral("0")
                                             : interruptedSessionIds.join(QLatin1Char(','));

  // A session generation is shared by all of its volumes. Rebuilding one
  // abandoned non-journal frontier therefore advances the session's plan
  // generation. Carry current-generation membership for every unaffected
  // enabled scope (journal-backed or non-journal state 0/2/3) before advancing
  // the session. The primary key starts with (session_id,path_key), and the
  // explicit prefix range keeps each update bounded to the scope rather than
  // scanning the complete ledger. The interrupted non-journal scope(s) are
  // intentionally omitted so their old membership is not mistaken for a
  // result of the rebuilt traversal.
  struct PreservedScopePrefix final
  {
    qint64 sessionId = 0;
    QByteArray pathKey;
  };
  QVector<PreservedScopePrefix> preservedScopePrefixes;
  if (!query.exec(
        QStringLiteral(
          "SELECT scope.session_id,scope.path_key "
          "FROM scan_discovery_scopes AS scope "
          "JOIN scan_discovery_volumes AS volume "
          "ON volume.session_id=scope.session_id AND volume.volume_key=scope.volume_key "
          "JOIN scan_discovery_sessions AS session ON session.id=scope.session_id "
          "WHERE scope.scope_kind=0 AND scope.enabled=1 "
          "AND scope.session_id IN ("
        )
        + interruptedSessionIdList
        + QStringLiteral(
          ") AND (volume.journal_supported=1 OR volume.state<>1) "
          "ORDER BY scope.session_id,scope.ordinal")))
  {
    return rollback(database, query, errorMessage);
  }
  while (query.next())
  {
    const qint64 sessionId = query.value(0).toLongLong();
    const QByteArray pathKey = query.value(1).toByteArray();
    if (!interruptedFallbackSessionIndexes.contains(sessionId) || pathKey.isEmpty())
    {
      return rollback(
        database,
        QStringLiteral("An unaffected scope has an invalid durable identity."),
        errorMessage);
    }
    preservedScopePrefixes.push_back({sessionId, pathKey});
  }
  if (query.lastError().isValid())
  {
    return rollback(database, query, errorMessage);
  }
  query.finish();

  QSqlQuery preserveMembership(database);
  if (!preserveMembership.prepare(QStringLiteral(
        "UPDATE scan_discovery_candidate_membership SET plan_generation=?, "
        "checked_generation=0 "
        "WHERE session_id=? AND plan_generation=? AND ("
        "prefix_id IN ("
        "SELECT id FROM scan_discovery_membership_prefixes WHERE session_id=? AND dir_key=? "
        "UNION "
        "SELECT id FROM scan_discovery_membership_prefixes WHERE session_id=? AND dir_key>=? AND dir_key<?"
        ") OR ("
        "prefix_id=(SELECT id FROM scan_discovery_membership_prefixes WHERE session_id=? AND dir_key=?) "
        "AND leaf_hash=?))")))
  {
    return rollback(database, preserveMembership, errorMessage);
  }
  for (const PreservedScopePrefix& scope : std::as_const(preservedScopePrefixes))
  {
    InterruptedFallbackSession& session =
      interruptedFallbackSessions[interruptedFallbackSessionIndexes.value(scope.sessionId)];
    const std::optional<CompactMembershipScopeRange> scopeRange =
      DurableScanState::compactMembershipScopeRange(scope.pathKey);
    if (!scopeRange.has_value())
    {
      return rollback(
        database,
        QStringLiteral("An unaffected scope path key has no finite prefix range."),
        errorMessage);
    }
    const CompactMembershipKeyParts exactParts =
      DurableScanState::compactMembershipKeyParts(scope.pathKey);
    preserveMembership.bindValue(0, session.generation + 1);
    preserveMembership.bindValue(1, session.id);
    preserveMembership.bindValue(2, session.generation);
    preserveMembership.bindValue(3, session.id);
    preserveMembership.bindValue(4, nonNullMembershipText(scopeRange->exactDirKey));
    preserveMembership.bindValue(5, session.id);
    preserveMembership.bindValue(6, nonNullMembershipText(scopeRange->subRangeStart));
    preserveMembership.bindValue(7, nonNullMembershipText(scopeRange->subRangeEnd));
    preserveMembership.bindValue(8, session.id);
    preserveMembership.bindValue(9, nonNullMembershipText(exactParts.dirKey));
    preserveMembership.bindValue(10, exactParts.leafHash);
    if (!preserveMembership.exec())
    {
      return rollback(database, preserveMembership, errorMessage);
    }
    const qint64 rowsPreserved = preserveMembership.numRowsAffected();
    if (
      rowsPreserved < 0
      || session.preservedCandidates
           > std::numeric_limits<qint64>::max() - rowsPreserved)
    {
      return rollback(
        database,
        QStringLiteral("The preserved candidate count is invalid."),
        errorMessage);
    }
    session.preservedCandidates += rowsPreserved;
    preserveMembership.finish();
  }

  // Only an abandoned non-journal traversal rebuild discards a discovery
  // frontier. Ordinary directory/file leases are returned to Pending below;
  // their current-generation membership rows remain durable, so invalidating
  // their count would make every process restart lose its live lower bound.
  if (!query.exec(
        QStringLiteral(
          "UPDATE scan_discovery_sessions SET candidate_plan_state=2, "
          "candidate_count_valid=0, discovered_candidates=0, updated_ms="
          "CAST(strftime('%s','now') AS INTEGER)*1000 WHERE id IN ("
        )
        + interruptedSessionIdList
        + QStringLiteral(") AND state<>6")))
  {
    return rollback(database, query, errorMessage);
  }
  // A non-journal consistency traversal may claim Complete only when one
  // whole pass finishes without a process/take boundary. State 1 on an
  // unsupported volume normally identifies an in-progress pass; the shared
  // predicate above exempts only a freshly reseeded, not-yet-admitted root.
  // Rebuild every other frontier from the authorized roots before ordinary
  // lease recovery so a cancelled or crashed pass never resumes from a
  // misleading prefix.
  QElapsedTimer fallbackDeleteTimer;
  fallbackDeleteTimer.start();
  if (!query.exec(
        QStringLiteral(
          "DELETE FROM scan_discovery_dirs WHERE id IN ("
          "SELECT directory.id "
          "FROM scan_discovery_volumes AS volume "
          "CROSS JOIN scan_discovery_sessions AS session "
          "CROSS JOIN scan_discovery_dirs AS directory "
          "INDEXED BY idx_scan_discovery_dirs_volume "
          "WHERE volume.session_id=session.id "
          "AND directory.session_id=volume.session_id "
          "AND directory.volume_key=volume.volume_key "
          "AND session.state<>6 AND session.id IN (")
        + interruptedSessionIdList
        + QStringLiteral(") AND volume.journal_supported=0 AND volume.state=1)")))
  {
    return rollback(database, query, errorMessage);
  }
  logRecoverySql(
    QStringLiteral("delete_interrupted_fallback_frontier"),
    0,
    query.numRowsAffected(),
    fallbackDeleteTimer.nsecsElapsed());
  QElapsedTimer fallbackRootInsertTimer;
  fallbackRootInsertTimer.start();
  if (!query.exec(
        QStringLiteral(
          "INSERT INTO scan_discovery_dirs("
          "session_id, scope_ordinal, generation, relative_path, relative_path_key, "
          "volume_key, directory_file_id, state) "
          "SELECT scope.session_id, scope.ordinal, session.generation + 1, '', X'00', "
          "scope.volume_key, scope.root_file_id, 0 "
          "FROM scan_discovery_scopes AS scope "
          "JOIN scan_discovery_sessions AS session ON session.id = scope.session_id "
          "JOIN scan_discovery_volumes AS volume "
          "ON volume.session_id = scope.session_id AND volume.volume_key = scope.volume_key "
          "WHERE scope.scope_kind = 0 AND scope.enabled = 1 "
          "AND volume.journal_supported = 0 AND volume.state = 1 "
          "AND session.state <> 6 AND session.id IN (")
        + interruptedSessionIdList
        + QStringLiteral(")")))
  {
    return rollback(database, query, errorMessage);
  }
  logRecoverySql(
    QStringLiteral("insert_interrupted_fallback_roots"),
    0,
    query.numRowsAffected(),
    fallbackRootInsertTimer.nsecsElapsed());
  QSqlQuery advanceSession(database);
  if (!advanceSession.prepare(QStringLiteral(
        "UPDATE scan_discovery_sessions SET generation=?, "
        "state=4,coverage_state=0,completed_ms=NULL,updated_ms=?, "
        // The restarted fallback frontier is open and incrementally exact.
        // Membership carried from unaffected scopes is the durable lower
        // bound; the rebuilt fallback traversal adds only newly observed keys.
        "candidate_plan_state=0,candidate_count_valid=1,discovered_candidates=?, "
        "unique_checked_count=0,unique_checked_count_valid=1 "
        "WHERE id=? AND generation=? AND state<>6")))
  {
    return rollback(database, advanceSession, errorMessage);
  }
  for (const InterruptedFallbackSession& session :
       std::as_const(interruptedFallbackSessions))
  {
    QElapsedTimer advanceSessionTimer;
    advanceSessionTimer.start();
    advanceSession.bindValue(0, session.generation + 1);
    advanceSession.bindValue(1, nowMs());
    advanceSession.bindValue(2, session.preservedCandidates);
    advanceSession.bindValue(3, session.id);
    advanceSession.bindValue(4, session.generation);
    if (!advanceSession.exec() || advanceSession.numRowsAffected() != 1)
    {
      return rollback(
        database,
        advanceSession.lastError().text().isEmpty()
          ? QStringLiteral("The interrupted fallback session could not be advanced.")
          : advanceSession.lastError().text(),
        errorMessage);
    }
    logRecoverySql(
      QStringLiteral("advance_interrupted_session"),
      session.id,
      advanceSession.numRowsAffected(),
      advanceSessionTimer.nsecsElapsed());
    advanceSession.finish();
  }
  // Admission counts are cumulative fairness history, not ownership leases.
  // A rebuilt non-journal volume starts a new generation, so discard only the
  // history for the state=1 volumes that were actually rebuilt.  Leave other
  // volumes in the same session untouched so their fairness ordering survives
  // a sibling-volume recovery.
  if (!interruptedFallbackSessions.isEmpty())
  {
    QElapsedTimer admissionResetTimer;
    admissionResetTimer.start();
    if (!query.exec(
          QStringLiteral(
            "UPDATE scan_discovery_volume_admission AS admission SET "
            "directory_lease_count=0,file_lease_count=0,"
            "updated_ms=CAST(strftime('%s','now') AS INTEGER)*1000 "
            "WHERE admission.session_id IN (")
            + interruptedSessionIdList
            + QStringLiteral(
              ") AND EXISTS(SELECT 1 FROM scan_discovery_volumes AS volume "
              "WHERE volume.session_id=admission.session_id "
              "AND volume.volume_key=admission.volume_key "
              "AND volume.journal_supported=0 AND volume.state=1)")))
    {
      return rollback(database, query, errorMessage);
    }
    logRecoverySql(
      QStringLiteral("reset_interrupted_volume_admission"),
      0,
      query.numRowsAffected(),
      admissionResetTimer.nsecsElapsed());
  }
  // Lease cleanup used to scan the complete frontier and files tables even
  // when only one session had abandoned work.  Keep the same recovery
  // semantics, including retired sessions, but find abandoned leases through
  // the existing (session_id,state,id) indexes and probe their children through
  // parent/directory-leading indexes. Without those explicit child indexes,
  // SQLite can scan a million-row session before applying an empty lease set.
  // Foreign keys guarantee that discovery rows belong to these session ids.
  QSqlQuery deleteLeasedChildDirectories(database);
  QSqlQuery deleteLeasedFiles(database);
  QSqlQuery deleteLeasedSpool(database);
  QSqlQuery resetLeasedDirectories(database);
  QSqlQuery resetLeasedFiles(database);
  QSqlQuery resetLeasedJournalCandidates(database);
  if (
    !deleteLeasedChildDirectories.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_dirs INDEXED BY idx_scan_discovery_dirs_parent_state "
      "WHERE session_id=? AND parent_directory_id IN ("
      "SELECT id FROM scan_discovery_dirs WHERE session_id=? AND state=1 AND cloud_backed=0)"))
    || !deleteLeasedFiles.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_files INDEXED BY idx_scan_discovery_files_directory "
      "WHERE session_id=? AND directory_id IN ("
      "SELECT id FROM scan_discovery_dirs WHERE session_id=? AND state=1 AND cloud_backed=0)"))
    || !deleteLeasedSpool.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_file_spool "
      "WHERE session_id=? AND directory_id IN ("
      "SELECT id FROM scan_discovery_dirs WHERE session_id=? AND state=1 AND cloud_backed=0)"))
    || !resetLeasedDirectories.prepare(QStringLiteral(
      "UPDATE scan_discovery_dirs SET state=0, lease_token=NULL, "
      "pending_file_jobs=CASE WHEN cloud_backed=1 THEN pending_file_jobs ELSE 0 END, "
      "retry_count=retry_count+1 "
      "WHERE session_id=? AND state=1"))
    || !resetLeasedFiles.prepare(QStringLiteral(
      "UPDATE scan_discovery_files SET state=0, retry_count=retry_count+1, "
      "updated_ms=CAST(strftime('%s','now') AS INTEGER)*1000 "
      "WHERE session_id=? AND state=1"))
    || !resetLeasedJournalCandidates.prepare(QStringLiteral(
      "UPDATE scan_discovery_journal_candidates SET state=0, lease_run_id=0, "
      "lease_token=NULL, updated_ms=MAX(updated_ms,CAST(strftime('%s','now') AS INTEGER)*1000) "
      "WHERE session_id=? AND state=1")))
  {
    return rollback(
      database,
      QStringLiteral("The recovery lease-cleanup statement could not be prepared."),
      errorMessage);
  }

  for (const qint64 sessionId : std::as_const(recoverySessionIds))
  {
    QElapsedTimer statementTimer;
    statementTimer.start();
    deleteLeasedChildDirectories.bindValue(0, sessionId);
    deleteLeasedChildDirectories.bindValue(1, sessionId);
    if (!deleteLeasedChildDirectories.exec())
    {
      return rollback(database, deleteLeasedChildDirectories, errorMessage);
    }
    const qint64 deletedChildDirectories = deleteLeasedChildDirectories.numRowsAffected();
    deleteLeasedChildDirectories.finish();
    logRecoverySql(
      QStringLiteral("delete_leased_child_directories"),
      sessionId,
      deletedChildDirectories,
      statementTimer.nsecsElapsed());

    statementTimer.restart();
    deleteLeasedFiles.bindValue(0, sessionId);
    deleteLeasedFiles.bindValue(1, sessionId);
    if (!deleteLeasedFiles.exec())
    {
      return rollback(database, deleteLeasedFiles, errorMessage);
    }
    const qint64 deletedLeasedFiles = deleteLeasedFiles.numRowsAffected();
    deleteLeasedFiles.finish();
    logRecoverySql(
      QStringLiteral("delete_leased_files"),
      sessionId,
      deletedLeasedFiles,
      statementTimer.nsecsElapsed());

    statementTimer.restart();
    deleteLeasedSpool.bindValue(0, sessionId);
    deleteLeasedSpool.bindValue(1, sessionId);
    if (!deleteLeasedSpool.exec())
    {
      return rollback(database, deleteLeasedSpool, errorMessage);
    }
    const qint64 deletedLeasedSpool = deleteLeasedSpool.numRowsAffected();
    deleteLeasedSpool.finish();
    logRecoverySql(
      QStringLiteral("delete_leased_file_spool"),
      sessionId,
      deletedLeasedSpool,
      statementTimer.nsecsElapsed());

    statementTimer.restart();
    resetLeasedDirectories.bindValue(0, sessionId);
    if (!resetLeasedDirectories.exec())
    {
      return rollback(database, resetLeasedDirectories, errorMessage);
    }
    const qint64 resetDirectoryRows = resetLeasedDirectories.numRowsAffected();
    resetLeasedDirectories.finish();
    logRecoverySql(
      QStringLiteral("reset_leased_directories"),
      sessionId,
      resetDirectoryRows,
      statementTimer.nsecsElapsed());

    statementTimer.restart();
    resetLeasedFiles.bindValue(0, sessionId);
    if (!resetLeasedFiles.exec())
    {
      return rollback(database, resetLeasedFiles, errorMessage);
    }
    const qint64 resetFileRows = resetLeasedFiles.numRowsAffected();
    resetLeasedFiles.finish();
    logRecoverySql(
      QStringLiteral("reset_leased_files"),
      sessionId,
      resetFileRows,
      statementTimer.nsecsElapsed());

    statementTimer.restart();
    resetLeasedJournalCandidates.bindValue(0, sessionId);
    if (!resetLeasedJournalCandidates.exec())
    {
      return rollback(database, resetLeasedJournalCandidates, errorMessage);
    }
    const qint64 resetJournalCandidateRows = resetLeasedJournalCandidates.numRowsAffected();
    resetLeasedJournalCandidates.finish();
    logRecoverySql(
      QStringLiteral("reset_leased_journal_candidates"),
      sessionId,
      resetJournalCandidateRows,
      statementTimer.nsecsElapsed());
  }
  // A resumable session can reach recovery with an invalid zero count while
  // its current-generation membership ledger is intact (for example after the
  // plan was invalidated but before a new producer fence). Seed an honest
  // lower bound once from that ledger. The validity bit remains false, so this
  // is shown as "at least" until the normal producer fence proves and closes
  // the exact plan.
  if (!query.exec(QStringLiteral(
        "UPDATE scan_discovery_sessions AS session SET discovered_candidates=("
        "SELECT COUNT(*) FROM scan_discovery_candidate_membership AS membership "
        "WHERE membership.session_id=session.id "
        "AND membership.plan_generation=session.generation), "
        "updated_ms=CAST(strftime('%s','now') AS INTEGER)*1000 "
        "WHERE session.state<>6 AND session.candidate_count_valid=0 "
        "AND session.discovered_candidates=0")))
  {
    return rollback(database, query, errorMessage);
  }
  // Cache-verifier work is leased only by a foreground scan operation. A
  // crash cannot prove whether the matching staged row was published, so
  // return abandoned leases to Pending and let the normal exact-path
  // publication transaction settle them idempotently.
  if (!query.exec(QStringLiteral(
        "UPDATE cache_validation_requeue SET state = 0, last_error = '' WHERE state = 1")))
  {
    return rollback(database, query, errorMessage);
  }
  // Retired completion work belongs to GC. Startup must neither recreate it
  // behind a persisted GC cursor nor resume its discovery completion machine.
  QSqlQuery enqueueCompletion(database);
  if (!enqueueCompletion.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO scan_directory_completion_queue("
        "session_id,directory_id,queued_ms) "
        "SELECT session_id,id,CAST(strftime('%s','now') AS INTEGER)*1000 "
        "FROM scan_discovery_dirs "
        "WHERE session_id=? AND state=2 AND pending_file_jobs=0 "
        "AND session_id IN (SELECT id FROM scan_discovery_sessions WHERE state<>6)")))
  {
    return rollback(database, enqueueCompletion, errorMessage);
  }
  for (const qint64 sessionId : std::as_const(recoverySessionIds))
  {
    QElapsedTimer statementTimer;
    statementTimer.start();
    enqueueCompletion.bindValue(0, sessionId);
    if (!enqueueCompletion.exec())
    {
      return rollback(database, enqueueCompletion, errorMessage);
    }
    const qint64 enqueuedCompletionRows = enqueueCompletion.numRowsAffected();
    enqueueCompletion.finish();
    logRecoverySql(
      QStringLiteral("backfill_completion_queue"),
      sessionId,
      enqueuedCompletionRows,
      statementTimer.nsecsElapsed());
  }
  QSqlQuery queuedSessions(database);
  if (!queuedSessions.exec(QStringLiteral(
        "SELECT DISTINCT session_id FROM scan_directory_completion_queue "
        "WHERE session_id IN (SELECT id FROM scan_discovery_sessions WHERE state<>6) "
        "ORDER BY session_id")))
  {
    return rollback(database, queuedSessions, errorMessage);
  }
  QVector<qint64> sessionIds;
  while (queuedSessions.next())
  {
    sessionIds.push_back(queuedSessions.value(0).toLongLong());
  }
  if (queuedSessions.lastError().isValid())
  {
    return rollback(database, queuedSessions, errorMessage);
  }
  queuedSessions.finish();
  for (const qint64 sessionId : std::as_const(sessionIds))
  {
    QElapsedTimer drainTimer;
    drainTimer.start();
    const std::optional<DirectoryCompletionDrainResult> drained =
      drainDirectoryCompletionQueueInTransaction(
        database, sessionId, kDirectoryCompletionBatchSize, errorMessage);
    if (!drained.has_value())
    {
      database.rollback();
      return false;
    }
    logRecoverySql(
      QStringLiteral("drain_completion_queue"),
      sessionId,
      drained->queueRowsProcessed,
      drainTimer.nsecsElapsed());
  }
  QElapsedTimer recoveryCommitTimer;
  recoveryCommitTimer.start();
  if (!database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  logRecoverySql(QStringLiteral("commit_recovery"), 0, 0, recoveryCommitTimer.nsecsElapsed());
  return true;
}

CompactMembershipKeyParts DurableScanState::compactMembershipKeyParts(const QByteArray& pathKey)
{
  const CompactMembershipKey parts = compactMembershipKeyForPathKey(pathKey);
  return CompactMembershipKeyParts{
    .dirKey = parts.dirKey,
    .leafHash = parts.leafHash,
  };
}

std::optional<CompactMembershipScopeRange> DurableScanState::compactMembershipScopeRange(
  const QByteArray& scopePathKey)
{
  int kind = 0;
  QString lexical;
  if (!decodeBinaryPathKey(scopePathKey, &kind, &lexical) || lexical.isEmpty())
  {
    return std::nullopt;
  }
  const QString prefix = nonNullMembershipText(QStringLiteral("WL1:%1:%2").arg(kind).arg(lexical));
  if (lexical.endsWith(QLatin1Char('/')))
  {
    return CompactMembershipScopeRange{
      .exactDirKey = prefix,
      .subRangeStart = prefix,
      .subRangeEnd = prefix.chopped(1) + QLatin1Char('0'),
    };
  }
  return CompactMembershipScopeRange{
    .exactDirKey = prefix,
    .subRangeStart = prefix + QLatin1Char('/'),
    .subRangeEnd = prefix + QLatin1Char('0'),
  };
}

std::optional<int> DurableScanState::lookupCandidateMembershipPlanGeneration(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& pathKey,
  QString* errorMessage)
{
  if (sessionId <= 0 || pathKey.isEmpty())
  {
    fail(QStringLiteral("The candidate membership lookup parameters are invalid."), errorMessage);
    return std::nullopt;
  }
  const CompactMembershipKeyParts parts = compactMembershipKeyParts(pathKey);
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT membership.plan_generation "
        "FROM scan_discovery_membership_prefixes AS prefix "
        "JOIN scan_discovery_candidate_membership AS membership "
        "ON membership.session_id=prefix.session_id AND membership.prefix_id=prefix.id "
        "WHERE prefix.session_id=? AND prefix.dir_key=? AND membership.leaf_hash=? LIMIT 1")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, nonNullMembershipText(parts.dirKey));
  query.bindValue(2, parts.leafHash);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  if (query.next())
  {
    return query.value(0).toInt();
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return 0;
}

bool DurableScanState::upsertCandidateMembershipKeys(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int planGeneration,
  const QVector<QByteArray>& pathKeys,
  qint64* changedCount,
  QString* errorMessage,
  const std::optional<int> checkedGeneration,
  const bool manageTransaction)
{
  if (changedCount != nullptr)
  {
    *changedCount = 0;
  }
  if (
    sessionId <= 0 || planGeneration < 0
    || (checkedGeneration.has_value() && *checkedGeneration < 0))
  {
    return fail(
      QStringLiteral("The candidate membership upsert parameters are invalid."), errorMessage);
  }
  QSet<QByteArray> uniqueKeys;
  uniqueKeys.reserve(pathKeys.size());
  for (const QByteArray& pathKey : pathKeys)
  {
    if (pathKey.isEmpty())
    {
      return fail(QStringLiteral("A candidate membership key is empty."), errorMessage);
    }
    uniqueKeys.insert(pathKey);
  }
  if (uniqueKeys.isEmpty())
  {
    return true;
  }
  QVector<QByteArray> orderedKeys = uniqueKeys.values().toVector();
  std::ranges::sort(orderedKeys);
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  qint64 changed = 0;
  if (!upsertDiscoveryCandidateMembershipKeys(
        database, sessionId, planGeneration, orderedKeys, &changed, errorMessage,
        checkedGeneration))
  {
    if (manageTransaction)
    {
      database.rollback();
    }
    return false;
  }
  if (manageTransaction && !database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  if (changedCount != nullptr)
  {
    *changedCount = changed;
  }
  return true;
}

bool DurableScanState::registerDiscoveryCandidatePathKeys(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<QByteArray>& pathKeys,
  qint64* insertedCount,
  QString* errorMessage)
{
  // Callers intentionally own the surrounding transaction so journal deletes,
  // staged upserts, and the ledger update commit or roll back together.
  return registerDiscoveryCandidatePathKeysInTransaction(
    database, sessionId, pathKeys, insertedCount, errorMessage);
}

bool DurableScanState::removeDiscoveryCandidatePathKeys(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<QByteArray>& pathKeys,
  qint64* removedCount,
  QString* errorMessage)
{
  return removeDiscoveryCandidatePathKeysInTransaction(
    database, sessionId, pathKeys, removedCount, errorMessage);
}

bool DurableScanState::invalidateDiscoveryCandidatePlan(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  return invalidateDiscoveryCandidatePlanInTransaction(database, sessionId, errorMessage);
}

}  // namespace dedup
