#include "DurableScanState.h"
#include "DurableScanStateInternal.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"

#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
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

constexpr int kDirectoryIssueRecoveryMaximumBatchRows = 64;

constexpr int kDirectoryIssueCircuitBreakerFailures = 16;

bool requireDirectoryIssueRecoverySession(
  QSqlDatabase& database, const qint64 sessionId, QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM scan_discovery_sessions AS session "
        "WHERE session.id=? AND session.state BETWEEN 0 AND 5 "
        "AND NOT EXISTS(SELECT 1 FROM scan_discovery_gc_cursor AS gc "
        "WHERE gc.session_id=session.id))")))
  {
    return fail(query, errorMessage);
  }
  query.bindValue(0, sessionId);
  if (!query.exec() || !query.next())
  {
    return fail(query, errorMessage);
  }
  // Completed sessions remain state 5 after retirement, including after GC
  // finishes. Their persistent cursor is therefore part of this check.
  return query.value(0).toBool()
         || fail(QStringLiteral(
                   "This issue belongs to historical scan work. Use the scan controls with "
                   "your current locations and exclusions to check the location again."),
                 errorMessage);
}

// Inverse of joinedDirectoryLocator() for an issue whose frontier row is gone.
QString relativeDirectoryPathForIssue(
  const QString& scopeLocator, const QString& directoryLocator, bool* valid)
{
  *valid = false;
  const QString scope = QDir::cleanPath(QDir::fromNativeSeparators(scopeLocator));
  const QString directory = QDir::cleanPath(QDir::fromNativeSeparators(directoryLocator));
  if (scope.isEmpty() || directory.isEmpty() || !pathContains(scope, directory))
  {
    return {};
  }
  if (normalizePathForCompare(scope) == normalizePathForCompare(directory))
  {
    *valid = true;
    return {};
  }
  const QString relative = QDir(scope).relativeFilePath(directory);
  if (
    relative.isEmpty() || relative == QStringLiteral(".") || relative == QStringLiteral("..")
    || relative.startsWith(QStringLiteral("../")) || QDir::isAbsolutePath(relative))
  {
    return {};
  }
  *valid = true;
  return relative;
}

struct DirectoryIssueFrontierRow
{
  bool present = false;
  int state = 0;
  qint64 parentDirectoryId = 0;
  bool hasDependentRows = false;
};

std::optional<DirectoryIssueFrontierRow> readDirectoryIssueFrontierRow(
  QSqlDatabase& database, const qint64 sessionId, const qint64 directoryId, QString* errorMessage)
{
  DirectoryIssueFrontierRow row;
  if (directoryId <= 0)
  {
    return row;
  }
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "SELECT dirs.state, dirs.parent_directory_id, "
    "EXISTS(SELECT 1 FROM scan_discovery_dirs AS child "
    "WHERE child.parent_directory_id=dirs.id) "
    "OR EXISTS(SELECT 1 FROM scan_discovery_files AS file WHERE file.directory_id=dirs.id) "
    "OR EXISTS(SELECT 1 FROM scan_discovery_file_spool AS spool "
    "WHERE spool.session_id=dirs.session_id AND spool.directory_id=dirs.id) "
    "FROM scan_discovery_dirs AS dirs "
    "WHERE dirs.id=? AND dirs.session_id=? AND dirs.state IN (2, 3) AND dirs.error<>'' "
    "AND dirs.error<>?"));
  query.bindValue(0, directoryId);
  query.bindValue(1, sessionId);
  // A failed walk awaiting its automatic retry is live frontier work, never an
  // issue's terminal row.
  query.bindValue(2, directoryTraversalRetryPendingMarker());
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  if (!query.next())
  {
    return row;
  }
  row.present = true;
  row.state = query.value(0).toInt();
  row.parentDirectoryId = query.value(1).isNull() ? 0 : query.value(1).toLongLong();
  row.hasDependentRows = query.value(2).toBool();
  return row;
}

// Requeues a terminal rejected frontier row for a fresh strict traversal.  A
// changed physical identity means the old child frontier belongs to a
// different directory; retire it before replaying the path so the new
// enumeration cannot inherit stale children or file jobs.
bool requeueDirectoryIssueRow(
  QSqlDatabase& database,
  const DirectoryIssueRecoveryCandidate& candidate,
  const QByteArray& replacementFileId,
  const qint64 retryStampMs,
  QString* errorMessage)
{
  QSqlQuery directory(database);
  directory.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET state = 0, lease_token = NULL, "
    "directory_file_id = ?, pending_file_jobs = 0, error = '', "
    "retry_count = retry_count + 1 WHERE id = ? AND session_id = ? AND state = 3"));
  directory.bindValue(
    0, replacementFileId.isEmpty() ? candidate.expectedFileId : replacementFileId);
  directory.bindValue(1, candidate.rejectedDirectoryId);
  directory.bindValue(2, candidate.sessionId);
  if (!directory.exec() || directory.numRowsAffected() != 1)
  {
    return fail(
      directory.lastError().text().isEmpty()
        ? QStringLiteral("The directory issue was no longer retryable.")
        : directory.lastError().text(),
      errorMessage);
  }
  if (!replacementFileId.isEmpty())
  {
    QSqlQuery descendants(database);
    descendants.prepare(QStringLiteral(
      "WITH RECURSIVE descendants(id) AS ("
      "SELECT id FROM scan_discovery_dirs WHERE parent_directory_id = ? AND session_id = ? "
      "UNION ALL "
      "SELECT child.id FROM scan_discovery_dirs AS child "
      "JOIN descendants AS parent ON child.parent_directory_id = parent.id "
      "WHERE child.session_id = ?) "
      "DELETE FROM scan_discovery_dirs WHERE session_id = ? AND id IN (SELECT id FROM descendants)"));
    descendants.bindValue(0, candidate.rejectedDirectoryId);
    descendants.bindValue(1, candidate.sessionId);
    descendants.bindValue(2, candidate.sessionId);
    descendants.bindValue(3, candidate.sessionId);
    if (!descendants.exec())
    {
      return fail(descendants, errorMessage);
    }
  }
  QSqlQuery issue(database);
  issue.prepare(QStringLiteral(
    "UPDATE scan_directory_issues SET retry_count = retry_count + 1, "
    "last_retry_ms = ? WHERE id = ? AND resolution = 0"));
  issue.bindValue(0, retryStampMs);
  issue.bindValue(1, candidate.issueId);
  if (!issue.exec() || issue.numRowsAffected() != 1)
  {
    return fail(
      issue.lastError().text().isEmpty()
        ? QStringLiteral("The directory issue history could not record the retry.")
        : issue.lastError().text(),
      errorMessage);
  }
  return true;
}

bool stampDirectoryIssue(
  QSqlDatabase& database,
  const qint64 issueId,
  const qint64 retryStampMs,
  const bool countAttempt,
  QString* errorMessage)
{
  QSqlQuery stamp(database);
  stamp.prepare(
    countAttempt
      ? QStringLiteral(
          "UPDATE scan_directory_issues SET retry_count = retry_count + 1, last_retry_ms = ? "
          "WHERE id = ? AND resolution = 0")
      : QStringLiteral(
          "UPDATE scan_directory_issues SET last_retry_ms = ? WHERE id = ? AND resolution = 0"));
  stamp.bindValue(0, retryStampMs);
  stamp.bindValue(1, issueId);
  return stamp.exec() ? true : fail(stamp, errorMessage);
}

bool closeDirectoryIssue(
  QSqlDatabase& database,
  const DirectoryIssueRecoveryCandidate& candidate,
  const DirectoryIssueResolution resolution,
  const qint64 retryStampMs,
  QString* errorMessage)
{
  // Close every active category recorded for the same path; the probe proves
  // the path, not a particular failure reason.
  QSqlQuery close(database);
  close.prepare(QStringLiteral(
    "UPDATE scan_directory_issues SET resolution = ?, resolved_ms = ?, "
    "retry_count = retry_count + 1, last_retry_ms = ? "
    "WHERE session_id = ? AND resolution = 0 AND scope_path_key = ? "
    "AND directory_path_key = ?"));
  close.bindValue(0, static_cast<int>(resolution));
  close.bindValue(1, nowMs());
  close.bindValue(2, retryStampMs);
  close.bindValue(3, candidate.sessionId);
  close.bindValue(4, candidate.scopePathKey);
  close.bindValue(5, candidate.directoryPathKey);
  return close.exec() ? true : fail(close, errorMessage);
}

// The directory is gone, so its terminal row must stop blocking completion.
// A pristine rejected row is removed (the parent is re-examined); a partially
// enumerated row keeps its children, which retire on their own when leased.
bool settleMissingFrontierRow(
  QSqlDatabase& database,
  const qint64 sessionId,
  const qint64 directoryId,
  const DirectoryIssueFrontierRow& row,
  QString* errorMessage)
{
  if (!row.present)
  {
    return true;
  }
  if (row.state == 3 && !row.hasDependentRows)
  {
    QSqlQuery remove(database);
    remove.prepare(QStringLiteral(
      "DELETE FROM scan_discovery_dirs WHERE id = ? AND session_id = ? AND state = 3"));
    remove.bindValue(0, directoryId);
    remove.bindValue(1, sessionId);
    if (!remove.exec())
    {
      return fail(remove, errorMessage);
    }
    return row.parentDirectoryId <= 0
           || enqueueDirectoryCompletionCandidate(
             database, sessionId, row.parentDirectoryId, errorMessage);
  }
  QSqlQuery clear(database);
  clear.prepare(QStringLiteral(
    "UPDATE scan_discovery_dirs SET error = '' WHERE id = ? AND session_id = ?"));
  clear.bindValue(0, directoryId);
  clear.bindValue(1, sessionId);
  if (!clear.exec())
  {
    return fail(clear, errorMessage);
  }
  return row.state != 2
         || enqueueDirectoryCompletionCandidate(database, sessionId, directoryId, errorMessage);
}

std::optional<bool> scopeFrontierSettled(
  QSqlDatabase& database, const qint64 sessionId, const int scopeOrdinal, QString* errorMessage)
{
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "SELECT EXISTS(SELECT 1 FROM scan_discovery_dirs "
    "WHERE session_id = ? AND scope_ordinal = ? AND state IN (0, 1, 2))"));
  query.bindValue(0, sessionId);
  query.bindValue(1, scopeOrdinal);
  if (!query.exec() || !query.next())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  return !query.value(0).toBool();
}

void accumulateRetryResult(DirectoryIssueRetryResult& total, const DirectoryIssueRetryResult& batch)
{
  total.retried += batch.retried;
  total.skipped += batch.skipped;
  total.missing += batch.missing;
  total.superseded += batch.superseded;
  total.failed += batch.failed;
  total.pending += batch.pending;
  total.replaced += batch.replaced;
  if (!batch.detail.isEmpty())
  {
    total.detail = batch.detail;
  }
}

}  // namespace

QSet<QByteArray> DirectoryIssueRecoveryPass::excludedScopeKeys() const
{
  QSet<QByteArray> keys;
  for (auto cursor = scopes.cbegin(); cursor != scopes.cend(); ++cursor)
  {
    if (cursor->unavailable || cursor->circuitBroken)
    {
      keys.insert(cursor.key());
    }
  }
  return keys;
}

std::optional<QVector<DirectoryIssueRecoveryCandidate>>
  DurableScanState::loadDirectoryIssueRecoveryBatch(
    QSqlDatabase& database,
    const qint64 sessionId,
    const DirectoryIssueRecoveryPass& pass,
    const DirectoryIssueRecoveryFilter& filter,
    const int maximumRows,
    QString* errorMessage)
{
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The directory issue recovery session is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!requireDirectoryIssueRecoverySession(database, sessionId, errorMessage))
  {
    return std::nullopt;
  }
  const int limit = std::clamp(maximumRows, 1, kDirectoryIssueRecoveryMaximumBatchRows);
  QString sql = QStringLiteral(
    "SELECT issue.id, issue.reason_category, scope.ordinal, issue.scope_path_key, "
    "issue.directory_path_key, scope.locator, scope.root_file_id, scope.root_volume_serial, "
    "scope.volume_key, issue.scope_locator, issue.directory_locator, "
    "(SELECT dirs.id FROM scan_discovery_dirs AS dirs "
    "WHERE dirs.session_id = issue.session_id AND dirs.scope_ordinal = scope.ordinal "
    "AND dirs.relative_path_key = issue.directory_path_key "
    "AND dirs.state IN (2, 3) AND dirs.error <> '' AND dirs.error <> ? "
    "ORDER BY dirs.generation DESC LIMIT 1) "
    "FROM scan_directory_issues AS issue "
    "JOIN scan_discovery_scopes AS scope "
    "ON scope.session_id = issue.session_id AND scope.scope_kind = 0 AND scope.enabled = 1 "
    "AND scope.path_key = issue.scope_path_key "
    "WHERE issue.session_id = ? AND issue.resolution = 0 AND ");
  sql += intrinsicProtectedPathSqlClause(QStringLiteral("issue.directory_locator"));
  // A row awaiting its automatic traversal retry is not an issue's terminal
  // frontier row; the retry's own lease re-proves the path.
  QVariantList values{directoryTraversalRetryPendingMarker(), sessionId};
  if (filter.issueId > 0)
  {
    sql += QStringLiteral(" AND issue.id = ?");
    values.push_back(filter.issueId);
  }
  else
  {
    // Every applied outcome stamps last_retry_ms with the pass start, so a
    // pass visits each row once and rotates still-failing rows to the back.
    sql += QStringLiteral(" AND issue.last_retry_ms < ?");
    values.push_back(pass.passStartMs);
  }
  if (!filter.scopeLocator.trimmed().isEmpty())
  {
    sql += QStringLiteral(
      " AND (lower(issue.scope_locator) = lower(?) OR lower(scope.locator) = lower(?))");
    values.push_back(filter.scopeLocator);
    values.push_back(filter.scopeLocator);
  }
  const QSet<QByteArray> excludedScopes = pass.excludedScopeKeys();
  if (!excludedScopes.isEmpty())
  {
    QStringList placeholders;
    for (const QByteArray& key : excludedScopes)
    {
      placeholders.push_back(QStringLiteral("?"));
      values.push_back(key);
    }
    sql += QStringLiteral(" AND issue.scope_path_key NOT IN (%1)")
             .arg(placeholders.join(QLatin1Char(',')));
  }
  sql += QStringLiteral(
    " ORDER BY issue.last_retry_ms ASC, issue.last_seen_ms ASC, issue.id ASC LIMIT ?");
  values.push_back(limit);

  QSqlQuery query(database);
  if (!query.prepare(sql))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  for (int index = 0; index < values.size(); ++index)
  {
    query.bindValue(index, values.at(index));
  }
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  QVector<DirectoryIssueRecoveryCandidate> candidates;
  QVector<QString> recordedScopeLocators;
  while (query.next())
  {
    DirectoryIssueRecoveryCandidate candidate;
    candidate.issueId = query.value(0).toLongLong();
    candidate.sessionId = sessionId;
    candidate.category = static_cast<DirectoryIssueReasonCategory>(
      std::clamp(query.value(1).toInt(), 0, static_cast<int>(DirectoryIssueReasonCategory::Other)));
    candidate.scopeOrdinal = query.value(2).toInt();
    candidate.scopePathKey = query.value(3).toByteArray();
    candidate.directoryPathKey = query.value(4).toByteArray();
    candidate.scopeLocator = query.value(5).toString();
    candidate.rootFileId = query.value(6).toByteArray();
    candidate.rootVolumeSerial = query.value(7).toByteArray();
    candidate.rootVolumeKey = query.value(8).toByteArray();
    recordedScopeLocators.push_back(query.value(9).toString());
    candidate.directoryLocator = query.value(10).toString();
    candidate.rejectedDirectoryId = query.value(11).isNull() ? 0 : query.value(11).toLongLong();
    candidates.push_back(std::move(candidate));
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.finish();

  QSqlQuery frontier(database);
  frontier.prepare(QStringLiteral(
    "SELECT relative_path, directory_file_id FROM scan_discovery_dirs "
    "WHERE id = ? AND session_id = ?"));
  for (qsizetype index = 0; index < candidates.size(); ++index)
  {
    DirectoryIssueRecoveryCandidate& candidate = candidates[index];
    bool relativeValid = false;
    if (candidate.rejectedDirectoryId > 0)
    {
      frontier.bindValue(0, candidate.rejectedDirectoryId);
      frontier.bindValue(1, sessionId);
      if (!frontier.exec())
      {
        fail(frontier, errorMessage);
        return std::nullopt;
      }
      if (frontier.next())
      {
        candidate.relativePath = QDir::fromNativeSeparators(frontier.value(0).toString());
        candidate.expectedFileId = frontier.value(1).toByteArray();
        relativeValid = true;
      }
      frontier.finish();
    }
    if (!relativeValid)
    {
      candidate.rejectedDirectoryId = 0;
      candidate.expectedFileId.clear();
      candidate.relativePath = relativeDirectoryPathForIssue(
        recordedScopeLocators.at(index), candidate.directoryLocator, &relativeValid);
      if (!relativeValid)
      {
        // An unresolvable locator is probed as not applicable and stamped.
        candidate.relativePath = QStringLiteral("..");
      }
    }
  }
  return candidates;
}

QVector<DirectoryIssueProbeOutcome> DurableScanState::probeDirectoryIssueRecoveryBatch(
  const QVector<DirectoryIssueRecoveryCandidate>& candidates,
  DirectoryIssueRecoveryPass& pass,
  const std::function<bool()>& cancelled)
{
  QVector<DirectoryIssueProbeOutcome> outcomes;
  outcomes.reserve(candidates.size());
  for (const DirectoryIssueRecoveryCandidate& candidate : candidates)
  {
    if (cancelled && cancelled())
    {
      break;
    }
    DirectoryIssueProbeOutcome outcome;
    outcome.candidate = candidate;
    DirectoryIssueRecoveryPass::ScopeState& scope = pass.scopes[candidate.scopePathKey];
    scope.locator = candidate.scopeLocator;
    if (scope.unavailable || scope.circuitBroken)
    {
      outcome.verdict = DirectoryIssueProbeVerdict::ScopeUnavailable;
      outcomes.push_back(std::move(outcome));
      continue;
    }
    if (
      candidate.relativePath == QStringLiteral("..")
      || isIntrinsicProtectedRootPath(candidate.directoryLocator.toStdWString()))
    {
      outcome.verdict = DirectoryIssueProbeVerdict::NotApplicable;
      outcomes.push_back(std::move(outcome));
      continue;
    }
    if (!scope.root)
    {
      // Probe relative to a root proven to be the recorded scope.  An
      // unmounted drive, offline share, or replaced root makes the whole scope
      // unavailable for this pass: absence below it proves nothing.
      // The scope row records the volume twice; a fallback rebuild refreshes
      // only volume_key, so either recorded value proves the same volume.
      FileInspectionResult root =
        inspectPhysicalDirectoryForTraversal(nativePath(candidate.scopeLocator));
      const QByteArray observedVolume =
        root ? volumeSerialBytes(root->identity.volumeSerial) : QByteArray{};
      if (
        !root || fileIdBytes(root->identity.fileId) != candidate.rootFileId
        || (observedVolume != candidate.rootVolumeSerial
            && observedVolume != candidate.rootVolumeKey))
      {
        scope.unavailable = true;
        outcome.verdict = DirectoryIssueProbeVerdict::ScopeUnavailable;
        outcome.detail = root ? QStringLiteral("The scan location was replaced.")
                              : fileIdentityErrorDescription(root.error());
        outcomes.push_back(std::move(outcome));
        continue;
      }
      scope.root = std::make_shared<InspectedFile>(std::move(*root));
    }
    if (candidate.relativePath.isEmpty())
    {
      outcome.verdict = DirectoryIssueProbeVerdict::Exists;
      outcome.observedFileId = fileIdBytes(scope.root->identity.fileId);
      outcomes.push_back(std::move(outcome));
      continue;
    }
    const FileInspectionResult opened = inspectPhysicalDirectoryChildForTraversal(
      *scope.root, nativePath(candidate.relativePath));
    if (opened)
    {
      outcome.observedFileId = fileIdBytes(opened->identity.fileId);
      outcome.verdict = outcome.observedFileId.size() == 16
                          ? DirectoryIssueProbeVerdict::Exists
                          : DirectoryIssueProbeVerdict::Failed;
      outcomes.push_back(std::move(outcome));
      continue;
    }
    const FileIdentityError& error = opened.error();
    if (isAuthoritativeMissingComponent(error))
    {
      if (anchorHandleStillLive(*scope.root))
      {
        outcome.verdict = DirectoryIssueProbeVerdict::Missing;
      }
      else
      {
        scope.unavailable = true;
        outcome.verdict = DirectoryIssueProbeVerdict::ScopeUnavailable;
      }
      outcomes.push_back(std::move(outcome));
      continue;
    }
    outcome.verdict = DirectoryIssueProbeVerdict::Failed;
    outcome.detail = fileIdentityErrorDescription(error);
    const QString failureKey = QStringLiteral("%1|%2|%3|%4")
                                 .arg(static_cast<int>(error.code))
                                 .arg(static_cast<int>(error.operation))
                                 .arg(static_cast<int>(error.nativeErrorDomain))
                                 .arg(error.nativeError);
    if (++scope.identicalFailures[failureKey] >= kDirectoryIssueCircuitBreakerFailures)
    {
      scope.circuitBroken = true;
    }
    outcomes.push_back(std::move(outcome));
  }
  return outcomes;
}

std::optional<DirectoryIssueRetryResult> DurableScanState::applyDirectoryIssueRecoveryOutcomes(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<DirectoryIssueProbeOutcome>& outcomes,
  const DirectoryIssueRecoveryPass& pass,
  QString* errorMessage)
{
  DirectoryIssueRetryResult result;
  if (sessionId <= 0)
  {
    fail(QStringLiteral("The directory issue recovery session is invalid."), errorMessage);
    return std::nullopt;
  }
  if (outcomes.isEmpty())
  {
    return result;
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto abort = [&]() -> std::optional<DirectoryIssueRetryResult> {
    database.rollback();
    return std::nullopt;
  };
  // The filesystem probe runs outside the writer. Retirement may have
  // committed since loading; missing GC rows are never proof of a clean walk.
  if (!requireDirectoryIssueRecoverySession(database, sessionId, errorMessage))
  {
    return abort();
  }
  const qint64 stamp = pass.passStartMs > 0 ? pass.passStartMs : nowMs();
  bool completionQueued = false;
  QHash<int, bool> settledScopes;
  QSqlQuery active(database);
  active.prepare(QStringLiteral(
    "SELECT 1 FROM scan_directory_issues WHERE id = ? AND session_id = ? AND resolution = 0"));
  for (const DirectoryIssueProbeOutcome& outcome : outcomes)
  {
    const DirectoryIssueRecoveryCandidate& candidate = outcome.candidate;
    // Load and apply are separate writer turns.  Skip rows another writer
    // closed in between instead of failing the whole batch.
    active.bindValue(0, candidate.issueId);
    active.bindValue(1, sessionId);
    if (!active.exec())
    {
      fail(active, errorMessage);
      return abort();
    }
    const bool stillActive = active.next();
    active.finish();
    if (!stillActive)
    {
      ++result.skipped;
      continue;
    }
    const auto frontier =
      readDirectoryIssueFrontierRow(database, sessionId, candidate.rejectedDirectoryId, errorMessage);
    if (!frontier.has_value())
    {
      return abort();
    }
    switch (outcome.verdict)
    {
      case DirectoryIssueProbeVerdict::ScopeUnavailable:
        // Nothing was attempted; the scope is excluded for the rest of the pass.
        ++result.skipped;
        break;
      case DirectoryIssueProbeVerdict::NotApplicable:
        if (!stampDirectoryIssue(database, candidate.issueId, stamp, false, errorMessage))
        {
          return abort();
        }
        ++result.skipped;
        break;
      case DirectoryIssueProbeVerdict::Missing:
        // A folder that no longer exists is not an issue: drop the archive
        // entries and cached files for the path and settle its frontier row.
        if (
          !dropVanishedDirectoryStateInTransaction(
            database, sessionId, candidate.scopeOrdinal, candidate.relativePath,
            candidate.directoryPathKey, errorMessage)
          || !settleMissingFrontierRow(
            database, sessionId, candidate.rejectedDirectoryId, *frontier, errorMessage))
        {
          return abort();
        }
        completionQueued = completionQueued || frontier->present;
        ++result.missing;
        ++result.skipped;
        break;
      case DirectoryIssueProbeVerdict::Exists:
      case DirectoryIssueProbeVerdict::Failed:
      {
        const bool requeueable =
          outcome.verdict == DirectoryIssueProbeVerdict::Exists && frontier->present
          && frontier->state == 3 && candidate.expectedFileId.size() == 16
          && (candidate.category == DirectoryIssueReasonCategory::SafeReopenFailure
              || candidate.category == DirectoryIssueReasonCategory::IdentityChanged);
        if (requeueable)
        {
          const QByteArray replacement =
            outcome.observedFileId == candidate.expectedFileId ? QByteArray{}
                                                               : outcome.observedFileId;
          if (!requeueDirectoryIssueRow(database, candidate, replacement, stamp, errorMessage))
          {
            return abort();
          }
          // A different folder now has this name: the archived failure and
          // the cached files described the old one.  Drop them and let the
          // requeued traversal judge the replacement afresh.
          if (
            !replacement.isEmpty() && !candidate.relativePath.isEmpty()
            && !dropVanishedDirectoryStateInTransaction(
              database, sessionId, candidate.scopeOrdinal, candidate.relativePath,
              candidate.directoryPathKey, errorMessage))
          {
            return abort();
          }
          ++result.retried;
          if (!replacement.isEmpty())
          {
            ++result.replaced;
          }
          break;
        }
        if (!frontier->present)
        {
          // An orphan: its frontier row was rebuilt, pruned, or retired.  Once
          // the scope walk has settled without re-recording the path, the
          // issue no longer describes outstanding work.
          auto settled = settledScopes.constFind(candidate.scopeOrdinal);
          if (settled == settledScopes.cend())
          {
            const auto proven =
              scopeFrontierSettled(database, sessionId, candidate.scopeOrdinal, errorMessage);
            if (!proven.has_value())
            {
              return abort();
            }
            settled = settledScopes.insert(candidate.scopeOrdinal, *proven);
          }
          if (*settled)
          {
            if (!closeDirectoryIssue(
                  database, candidate, DirectoryIssueResolution::Resolved, stamp, errorMessage))
            {
              return abort();
            }
            ++result.superseded;
            ++result.skipped;
            break;
          }
        }
        const bool failed = outcome.verdict == DirectoryIssueProbeVerdict::Failed;
        if (!stampDirectoryIssue(database, candidate.issueId, stamp, failed, errorMessage))
        {
          return abort();
        }
        if (failed)
        {
          ++result.failed;
          result.detail = outcome.detail;
        }
        else
        {
          ++result.pending;
        }
        ++result.skipped;
        break;
      }
    }
  }
  if (
    completionQueued
    && !drainDirectoryCompletionQueueInTransaction(
          database, sessionId, kDirectoryCompletionBatchSize, errorMessage)
          .has_value())
  {
    return abort();
  }
  if (result.retried > 0)
  {
    QSqlQuery session(database);
    session.prepare(QStringLiteral(
      "UPDATE scan_discovery_sessions SET state = 4, coverage_state = 0, "
      "completed_ms = NULL, updated_ms = ?, error = ? WHERE id = ? AND state <> 6"));
    session.bindValue(0, nowMs());
    session.bindValue(
      1,
      pass.manualRetry
        ? QStringLiteral("Directory issues were manually queued for retry.")
        : QStringLiteral("Directory issue recovery queued retry work."));
    session.bindValue(2, sessionId);
    if (!session.exec())
    {
      fail(session, errorMessage);
      return abort();
    }
  }
  if (!database.commit())
  {
    fail(database.lastError().text(), errorMessage);
    database.rollback();
    return std::nullopt;
  }
  return result;
}

std::optional<DirectoryIssueRetryResult> DurableScanState::recoverDirectoryIssues(
  const DirectoryIssueWriterRunner& runOnWriter,
  const qint64 sessionId,
  DirectoryIssueRecoveryPass& pass,
  const DirectoryIssueRecoveryFilter& filter,
  const DirectoryIssueRecoveryBudget& budget,
  const std::function<bool()>& cancelled,
  QString* errorMessage)
{
  DirectoryIssueRetryResult total;
  if (sessionId <= 0 || !runOnWriter)
  {
    fail(QStringLiteral("The directory issue recovery session is invalid."), errorMessage);
    return std::nullopt;
  }
  if (pass.passStartMs <= 0)
  {
    pass.passStartMs = nowMs();
  }
  const int batchRows = std::clamp(budget.batchRows, 1, kDirectoryIssueRecoveryMaximumBatchRows);
  QElapsedTimer elapsed;
  elapsed.start();
  QString error;
  bool normalized = false;
  runOnWriter([&](QSqlDatabase& database) {
    if (!database.transaction())
    {
      error = database.lastError().text();
      return;
    }
    normalized = requireDirectoryIssueRecoverySession(database, sessionId, &error)
                 && normalizeDirectoryIssuesInTransaction(database, sessionId, &error);
    if (!normalized || !database.commit())
    {
      if (normalized)
      {
        error = database.lastError().text();
        normalized = false;
      }
      database.rollback();
    }
  });
  if (!normalized)
  {
    fail(error.isEmpty() ? QStringLiteral("Directory issues could not be normalized.") : error,
         errorMessage);
    return std::nullopt;
  }
  for (int batch = 0;; ++batch)
  {
    if (
      batch >= budget.maximumBatches || elapsed.elapsed() >= budget.maximumElapsedMs
      || (cancelled && cancelled()))
    {
      total.moreRemaining = true;
      break;
    }
    std::optional<QVector<DirectoryIssueRecoveryCandidate>> candidates;
    runOnWriter([&](QSqlDatabase& database) {
      candidates =
        loadDirectoryIssueRecoveryBatch(database, sessionId, pass, filter, batchRows, &error);
    });
    if (!candidates.has_value())
    {
      fail(error, errorMessage);
      return std::nullopt;
    }
    if (candidates->isEmpty())
    {
      break;
    }
    const QVector<DirectoryIssueProbeOutcome> outcomes =
      probeDirectoryIssueRecoveryBatch(*candidates, pass, cancelled);
    std::optional<DirectoryIssueRetryResult> applied;
    runOnWriter([&](QSqlDatabase& database) {
      applied = applyDirectoryIssueRecoveryOutcomes(database, sessionId, outcomes, pass, &error);
    });
    if (!applied.has_value())
    {
      fail(error, errorMessage);
      return std::nullopt;
    }
    accumulateRetryResult(total, *applied);
    if (filter.issueId > 0 || candidates->size() < batchRows)
    {
      break;
    }
    if (outcomes.size() < candidates->size())
    {
      total.moreRemaining = true;
      break;
    }
  }
  for (auto cursor = pass.scopes.cbegin(); cursor != pass.scopes.cend(); ++cursor)
  {
    if (cursor->unavailable)
    {
      total.unavailableScopes.push_back(cursor->locator);
    }
    else if (cursor->circuitBroken)
    {
      total.circuitBrokenScopes.push_back(cursor->locator);
    }
  }
  return total;
}

bool DurableScanState::retryDirectoryIssue(
  QSqlDatabase& database,
  const qint64 issueId,
  const bool manualRetry,
  QString* errorMessage,
  DirectoryIssueRetryResult* outcome)
{
  if (issueId <= 0)
  {
    return fail(QStringLiteral("The directory issue identifier is invalid."), errorMessage);
  }
  QSqlQuery issue(database);
  issue.prepare(QStringLiteral(
    "SELECT session_id FROM scan_directory_issues WHERE id = ? AND resolution = 0"));
  issue.bindValue(0, issueId);
  if (!issue.exec() || !issue.next())
  {
    return fail(
      issue.lastError().text().isEmpty()
        ? QStringLiteral("Only an active directory issue can be retried.")
        : issue.lastError().text(),
      errorMessage);
  }
  const qint64 sessionId = issue.value(0).toLongLong();
  issue.finish();
  DirectoryIssueRecoveryPass pass;
  pass.manualRetry = manualRetry;
  DirectoryIssueRecoveryFilter filter;
  filter.issueId = issueId;
  const auto result = recoverDirectoryIssues(
    [&database](const std::function<void(QSqlDatabase&)>& work) { work(database); },
    sessionId,
    pass,
    filter,
    DirectoryIssueRecoveryBudget{.batchRows = 1, .maximumBatches = 1},
    {},
    errorMessage);
  if (!result.has_value())
  {
    return false;
  }
  if (outcome != nullptr)
  {
    *outcome = *result;
  }
  return directoryIssueRetryHandled(*result, errorMessage);
}

bool directoryIssueRetryHandled(const DirectoryIssueRetryResult& result, QString* errorMessage)
{
  if (result.retried > 0 || result.missing > 0 || result.superseded > 0)
  {
    return true;
  }
  if (!result.unavailableScopes.isEmpty() || !result.circuitBrokenScopes.isEmpty())
  {
    return fail(
      QStringLiteral(
        "The scan location is not reachable or was replaced; the issue remains active."),
      errorMessage);
  }
  if (result.failed > 0)
  {
    return fail(
      result.detail.isEmpty()
        ? QStringLiteral("The directory still cannot be opened; the issue remains active.")
        : QStringLiteral("The directory still cannot be opened (%1); the issue remains active.")
            .arg(result.detail),
      errorMessage);
  }
  if (result.pending > 0)
  {
    return fail(
      QStringLiteral(
        "The directory exists but is not waiting in the current scan; the next scan of its "
        "location will check it again."),
      errorMessage);
  }
  return fail(
    QStringLiteral("Only an active directory issue inside an included scan location can be retried."),
    errorMessage);
}

std::optional<DirectoryIssueRetryResult> DurableScanState::retryDirectoryIssuesForScope(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QString& scopeLocator,
  const bool manualRetry,
  const int maximumRows,
  QString* errorMessage)
{
  if (sessionId <= 0 || scopeLocator.trimmed().isEmpty())
  {
    fail(QStringLiteral("The directory issue retry scope is invalid."), errorMessage);
    return std::nullopt;
  }
  DirectoryIssueRecoveryPass pass;
  pass.manualRetry = manualRetry;
  DirectoryIssueRecoveryFilter filter;
  filter.scopeLocator = scopeLocator;
  return recoverDirectoryIssues(
    [&database](const std::function<void(QSqlDatabase&)>& work) { work(database); },
    sessionId,
    pass,
    filter,
    DirectoryIssueRecoveryBudget{.batchRows = maximumRows, .maximumBatches = 1},
    {},
    errorMessage);
}

std::optional<DirectoryIssueRetryResult> DurableScanState::recoverSafeReopenIssues(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int maximumRows,
  QString* errorMessage)
{
  DirectoryIssueRecoveryPass pass;
  return recoverDirectoryIssues(
    [&database](const std::function<void(QSqlDatabase&)>& work) { work(database); },
    sessionId,
    pass,
    {},
    DirectoryIssueRecoveryBudget{.batchRows = maximumRows, .maximumBatches = 1},
    {},
    errorMessage);
}

}  // namespace dedup
