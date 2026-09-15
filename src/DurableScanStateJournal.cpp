#include "DurableScanState.h"
#include "DurableScanStateInternal.h"
#include "PathUtils.h"

#include <QtCore/QDir>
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

JournalCandidateRecord journalCandidateFromQuery(const QSqlQuery& query)
{
  JournalCandidateRecord candidate;
  candidate.id = query.value(0).toLongLong();
  candidate.sessionId = query.value(1).toLongLong();
  candidate.generation = query.value(2).toInt();
  candidate.scopeOrdinal = query.value(3).toInt();
  candidate.volumeKey = query.value(4).toByteArray();
  candidate.path = query.value(5).toString();
  candidate.pathKey = query.value(6).toByteArray();
  candidate.relativePath = query.value(7).toString();
  candidate.volumeSerial = query.value(8).toByteArray();
  candidate.fileId = query.value(9).toByteArray();
  candidate.parentVolumeSerial = query.value(10).toByteArray();
  candidate.parentFileId = query.value(11).toByteArray();
  candidate.mediaType = static_cast<MediaType>(query.value(12).toInt());
  candidate.sizeBytes = query.value(13).toLongLong();
  candidate.fileCreatedMs = query.value(14).toLongLong();
  candidate.fileModifiedMs = query.value(15).toLongLong();
  candidate.fileAccessedMs = query.value(16).toLongLong();
  candidate.attributes = query.value(17).toUInt();
  candidate.sourceUsn = query.value(18).toLongLong();
  candidate.operation = static_cast<JournalMaterializationOperation>(query.value(19).toInt());
  candidate.admissionScanRunId = query.value(20).toLongLong();
  candidate.operationId = query.value(21).toString();
  candidate.state = static_cast<JournalCandidateState>(query.value(22).toInt());
  candidate.leaseRunId = query.value(23).toLongLong();
  candidate.leaseToken = query.value(24).toByteArray();
  candidate.error = query.value(25).toString();
  return candidate;
}

QString journalCandidateSelectColumns()
{
  return QStringLiteral(
    "id,session_id,generation,scope_ordinal,volume_key,path,path_key,relative_path,"
    "volume_serial,file_id,parent_volume_serial,parent_file_id,media_type,size_bytes,"
    "file_created_ms,file_modified_ms,file_accessed_ms,attributes,source_usn,operation,"
    "admission_scan_run_id,operation_id,state,lease_run_id,lease_token,error");
}

bool validJournalCandidateOperation(const JournalMaterializationOperation operation)
{
  const int value = static_cast<int>(operation);
  return value >= static_cast<int>(JournalMaterializationOperation::Add)
         && value <= static_cast<int>(JournalMaterializationOperation::Rename);
}

bool sameJournalCandidateImmutableMetadata(
  const JournalCandidateRecord& left, const JournalCandidateRecord& right)
{
  return left.sessionId == right.sessionId && left.generation == right.generation
         && left.scopeOrdinal == right.scopeOrdinal && left.volumeKey == right.volumeKey
         && left.path == right.path && left.pathKey == right.pathKey
         && left.relativePath == right.relativePath && left.volumeSerial == right.volumeSerial
         && left.fileId == right.fileId && left.parentVolumeSerial == right.parentVolumeSerial
         && left.parentFileId == right.parentFileId && left.mediaType == right.mediaType
         && left.sizeBytes == right.sizeBytes && left.fileCreatedMs == right.fileCreatedMs
         && left.fileModifiedMs == right.fileModifiedMs
         && left.fileAccessedMs == right.fileAccessedMs
         && left.attributes == right.attributes && left.sourceUsn == right.sourceUsn
         && left.operation == right.operation;
}

bool validateJournalCandidateInput(
  const JournalCandidateRecord& candidate,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  const qint64 admissionScanRunId,
  const QString& operationId,
  QString* errorMessage)
{
  if (
    (candidate.id != 0 && candidate.id < 0)
    || (candidate.sessionId != 0 && candidate.sessionId != sessionId)
    || (candidate.generation != 0 && candidate.generation != expectedIdentity.generation)
    || candidate.scopeOrdinal < 0 || candidate.volumeKey.isEmpty() || candidate.path.isEmpty()
    || candidate.pathKey.isEmpty() || candidate.relativePath.isEmpty()
    || !validIdentity(candidate.volumeSerial, 8) || !validIdentity(candidate.fileId, 16)
    || !validIdentity(candidate.parentVolumeSerial, 8)
    || !validIdentity(candidate.parentFileId, 16)
    || static_cast<int>(candidate.mediaType) < 0 || static_cast<int>(candidate.mediaType) > 2
    || candidate.sizeBytes < 0 || candidate.fileCreatedMs < 0 || candidate.fileModifiedMs < 0
    || candidate.fileAccessedMs < 0 || candidate.sourceUsn < 0
    || !validJournalCandidateOperation(candidate.operation)
    || candidate.state != JournalCandidateState::Pending || candidate.leaseRunId != 0
    || !candidate.leaseToken.isEmpty()
    || (candidate.admissionScanRunId != 0
        && candidate.admissionScanRunId != admissionScanRunId)
    || (!candidate.operationId.isEmpty() && candidate.operationId != operationId))
  {
    return fail(QStringLiteral("A journal candidate admission row is invalid."), errorMessage);
  }
  if (admissionScanRunId < 0 || operationId.trimmed().isEmpty() || operationId.size() > 256)
  {
    return fail(QStringLiteral("The journal candidate admission identity is invalid."), errorMessage);
  }
  return true;
}

bool sameJournalMaterializationIdentity(
  const JournalMaterializationWitness& left,
  const JournalMaterializationWitness& right)
{
  return left.sessionId == right.sessionId && left.volumeKey == right.volumeKey
         && left.generation == right.generation
         && left.authorizationEpoch == right.authorizationEpoch
         && left.configurationDigest == right.configurationDigest
         && left.volumeSerial == right.volumeSerial && left.journalId == right.journalId
         && left.fixedFenceUsn == right.fixedFenceUsn
         && left.initialCursorUsn == right.initialCursorUsn;
}

bool validateJournalMaterializationWitness(
  const JournalMaterializationWitness& witness,
  QString* errorMessage)
{
  if (witness.sessionId <= 0 || witness.volumeKey.isEmpty() || witness.generation <= 0
      || witness.configurationDigest.isEmpty() || !validIdentity(witness.volumeSerial, 8)
      || witness.journalId.isEmpty() || witness.fixedFenceUsn < 0
      || witness.initialCursorUsn < -1 || witness.materializedCursorUsn < 0
      || (witness.initialCursorUsn >= 0
          && witness.initialCursorUsn > witness.materializedCursorUsn)
      || (witness.allObligationsOwned && witness.initialCursorUsn < 0)
      || witness.materializedCursorUsn > witness.fixedFenceUsn)
  {
    return fail(
      QStringLiteral("The persisted journal materialization witness is malformed."),
      errorMessage);
  }
  return true;
}

std::optional<JournalMaterializationWitness> loadJournalMaterializationWitnessRow(
  const QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& volumeKey,
  QString* errorMessage,
  bool* found = nullptr)
{
  if (found != nullptr)
  {
    *found = false;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT session_id,volume_key,generation,authorization_epoch,"
        "configuration_digest,volume_serial,journal_id,fixed_fence_usn,"
        "initial_cursor_usn,materialized_cursor_usn,all_obligations_owned "
        "FROM scan_discovery_journal_materialization_witness "
        "WHERE session_id=? AND volume_key=?")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, volumeKey);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  if (!query.next())
  {
    if (query.lastError().isValid())
    {
      fail(query, errorMessage);
      return std::nullopt;
    }
    return std::nullopt;
  }
  if (found != nullptr)
  {
    *found = true;
  }
  JournalMaterializationWitness witness;
  witness.sessionId = query.value(0).toLongLong();
  witness.volumeKey = query.value(1).toByteArray();
  witness.generation = query.value(2).toInt();
  witness.authorizationEpoch = query.value(3).toULongLong();
  witness.configurationDigest = query.value(4).toByteArray();
  witness.volumeSerial = query.value(5).toByteArray();
  witness.journalId = query.value(6).toByteArray();
  witness.fixedFenceUsn = query.value(7).toLongLong();
  witness.initialCursorUsn = query.value(8).toLongLong();
  witness.materializedCursorUsn = query.value(9).toLongLong();
  const int persistedProof = query.value(10).toInt();
  if (persistedProof < 0 || persistedProof > 1)
  {
    fail(
      QStringLiteral("The persisted journal materialization proof flag is malformed."),
      errorMessage);
    return std::nullopt;
  }
  witness.allObligationsOwned = persistedProof == 1;
  if (!validateJournalMaterializationWitness(witness, errorMessage))
  {
    return std::nullopt;
  }
  return witness;
}

bool validJournalMaterializationRecord(
  const JournalMaterializationDispositionRecord& record,
  const qint64 fromUsnInclusive,
  const qint64 toUsnExclusive,
  QString* errorMessage)
{
  if (record.queueId <= 0 || record.usn < fromUsnInclusive || record.usn >= toUsnExclusive)
  {
    return fail(
      QStringLiteral("A journal materialization disposition is outside its page."),
      errorMessage);
  }
  const int operation = static_cast<int>(record.operation);
  const int disposition = static_cast<int>(record.disposition);
  const int candidateKind = static_cast<int>(record.candidateKind);
  if (operation < static_cast<int>(JournalMaterializationOperation::Irrelevant)
      || operation > static_cast<int>(JournalMaterializationOperation::Rename)
      || disposition < static_cast<int>(JournalMaterializationDisposition::OwnedValidation)
      || disposition > static_cast<int>(JournalMaterializationDisposition::Ignored)
      || candidateKind < static_cast<int>(JournalMaterializationCandidateKind::NormalDiscoveryFile)
      || candidateKind > static_cast<int>(JournalMaterializationCandidateKind::JournalCandidateLane))
  {
    return fail(QStringLiteral("A journal materialization disposition enum is invalid."), errorMessage);
  }
  // A conflict/deferred disposition is an explicit proof that the event was
  // examined but could not be represented as a candidate yet.  Native USN
  // resolution can legitimately leave both locators empty (for example a
  // deleted/ambiguous identity), so requiring a path key for those typed
  // obligations would prevent the materializer from advancing its bounded
  // witness without fabricating a path.  Owned/ignored rows still require
  // the exact path identity appropriate to their operation.
  if (record.pathKey.isEmpty()
      && record.disposition != JournalMaterializationDisposition::DeferredNextGeneration
      && record.disposition != JournalMaterializationDisposition::Conflict
      && record.operation != JournalMaterializationOperation::Irrelevant)
  {
    return fail(QStringLiteral("A journal materialization path key is empty."), errorMessage);
  }
  if (record.disposition == JournalMaterializationDisposition::OwnedValidation
      && (record.operation == JournalMaterializationOperation::Irrelevant || record.candidateId <= 0))
  {
    return fail(
      QStringLiteral("An owned journal materialization requires a durable candidate."),
      errorMessage);
  }
  if ((record.disposition == JournalMaterializationDisposition::DeferredNextGeneration
       || record.disposition == JournalMaterializationDisposition::Conflict)
      && record.obligation.trimmed().isEmpty())
  {
    return fail(
      QStringLiteral("A deferred or conflicting journal materialization requires an obligation."),
      errorMessage);
  }
  if (record.disposition == JournalMaterializationDisposition::Ignored
      && (record.operation != JournalMaterializationOperation::Irrelevant
          || record.candidateId != 0 || !record.obligation.isEmpty()))
  {
    return fail(
      QStringLiteral("An ignored journal materialization has unexpected ownership data."),
      errorMessage);
  }
  return true;
}

bool markJournalStageRunInTransaction(
  QSqlDatabase& database,
  const qint64 scanRunId,
  const qint64 sessionId,
  const int generation,
  const qint64 leaseRunId,
  const QByteArray& leaseToken,
  QString* errorMessage)
{
  if (scanRunId <= 0 || sessionId <= 0 || generation <= 0 || leaseRunId <= 0
      || leaseToken.isEmpty())
  {
    return fail(QStringLiteral("The journal stage-run marker identity is invalid."), errorMessage);
  }
  QSqlQuery existing(database);
  if (!existing.prepare(QStringLiteral(
        "SELECT session_id,generation,lease_run_id,lease_token "
        "FROM scan_journal_stage_run_markers WHERE scan_run_id=?")))
  {
    return fail(existing, errorMessage);
  }
  existing.bindValue(0, scanRunId);
  if (!existing.exec())
  {
    return fail(existing, errorMessage);
  }
  const qint64 timestamp = nowMs();
  if (existing.next())
  {
    if (existing.value(0).toLongLong() != sessionId
        || existing.value(1).toInt() != generation
        || existing.value(2).toLongLong() != leaseRunId
        || existing.value(3).toByteArray() != leaseToken)
    {
      return fail(
        QStringLiteral("The journal stage-run marker is owned by another page."), errorMessage);
    }
    QSqlQuery refresh(database);
    if (!refresh.prepare(QStringLiteral(
          "UPDATE scan_journal_stage_run_markers SET updated_ms=? WHERE scan_run_id=?")))
    {
      return fail(refresh, errorMessage);
    }
    refresh.bindValue(0, timestamp);
    refresh.bindValue(1, scanRunId);
    if (!refresh.exec() || refresh.numRowsAffected() != 1)
    {
      return fail(refresh, errorMessage);
    }
    return true;
  }
  QSqlQuery insert(database);
  if (!insert.prepare(QStringLiteral(
        "INSERT INTO scan_journal_stage_run_markers("
        "scan_run_id,session_id,generation,lease_run_id,lease_token,created_ms,updated_ms) "
        "VALUES(?,?,?,?,?,?,?)")))
  {
    return fail(insert, errorMessage);
  }
  insert.bindValue(0, scanRunId);
  insert.bindValue(1, sessionId);
  insert.bindValue(2, generation);
  insert.bindValue(3, leaseRunId);
  insert.bindValue(4, leaseToken);
  insert.bindValue(5, timestamp);
  insert.bindValue(6, timestamp);
  if (!insert.exec())
  {
    return fail(insert, errorMessage);
  }
  return true;
}

bool verifyPreparedStageRunHasNoLeasedIds(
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
          "SELECT id FROM scan_discovery_files WHERE session_id=? AND state=1 "
          "AND id IN (%1) LIMIT 1")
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
    if (query.next())
    {
      return fail(
        QStringLiteral("The Prepared stage-run still owns leased file %1.")
          .arg(query.value(0).toLongLong()),
        errorMessage);
    }
    if (query.lastError().isValid())
    {
      return fail(query, errorMessage);
    }
  }
  return true;
}

}  // namespace

bool DurableScanState::enqueueJournalChanges(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QVector<DiscoveryChange>& changes,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (changes.size() > kMaximumJournalPageRecords)
  {
    return fail(QStringLiteral("A journal page exceeds the durable page limit."), errorMessage);
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const auto failEnqueue = [&database, errorMessage, manageTransaction](const QString& message) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(message, errorMessage);
  };
  const auto failEnqueueQuery = [&database, errorMessage, manageTransaction](const QSqlQuery& query) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(query, errorMessage);
  };
  QSqlQuery query(database);
  query.prepare(QStringLiteral(
    "INSERT OR IGNORE INTO scan_change_queue("
    "session_id, volume_key, usn, reason_mask, file_id, parent_file_id, old_path_key, "
    "new_path_key, change_kind, state) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, 0)"));
  qint64 insertedChanges = 0;
  QHash<QByteArray, qint64> earliestInsertedUsnByVolume;
  for (const DiscoveryChange& change : changes)
  {
    if (
      change.volumeKey.isEmpty() || change.usn < 0 || !validIdentity(change.fileId, 16)
      || !validIdentity(change.parentFileId, 16) || change.changeKind < 0 || change.changeKind > 4)
    {
      return failEnqueue(QStringLiteral("A journal change is invalid."));
    }
    query.bindValue(0, sessionId);
    query.bindValue(1, change.volumeKey);
    query.bindValue(2, change.usn);
    query.bindValue(3, change.reasonMask);
    query.bindValue(4, change.fileId);
    query.bindValue(5, change.parentFileId);
    query.bindValue(6, change.oldPathKey.isEmpty() ? QVariant() : QVariant(change.oldPathKey));
    query.bindValue(7, change.newPathKey.isEmpty() ? QVariant() : QVariant(change.newPathKey));
    query.bindValue(8, change.changeKind);
    if (!query.exec())
    {
      return failEnqueueQuery(query);
    }
    if (query.numRowsAffected() == 1)
    {
      ++insertedChanges;
      const auto existing = earliestInsertedUsnByVolume.constFind(change.volumeKey);
      if (existing == earliestInsertedUsnByVolume.cend() || change.usn < existing.value())
      {
        earliestInsertedUsnByVolume.insert(change.volumeKey, change.usn);
      }
    }
  }
  if (insertedChanges > 0)
  {
    // A closed candidate plan is an immutable snapshot.  Mutating it here
    // would invalidate the published total and let a late journal producer
    // mutate the current generation.  The caller must route these changes to
    // a successor session instead; rollback also removes the just-inserted
    // queue rows, so no hidden partial producer state remains.
    QSqlQuery planState(database);
    planState.prepare(QStringLiteral(
      "SELECT candidate_plan_state FROM scan_discovery_sessions "
      "WHERE id=? AND state<>6"));
    planState.bindValue(0, sessionId);
    if (!planState.exec() || !planState.next())
    {
      return failEnqueue(
        planState.lastError().text().isEmpty()
          ? QStringLiteral("The journal discovery session is unavailable.")
          : planState.lastError().text());
    }
    if (planState.value(0).toInt()
        == static_cast<int>(DiscoveryCandidatePlanState::Closed))
    {
      return failEnqueue(QStringLiteral(
        "Candidate plan closed: journal changes require successor routing."));
    }
  }
  if (insertedChanges == 0)
  {
    // INSERT OR IGNORE may receive an empty page or a replay of rows that are
    // already durable. Such a replay is a no-op: it must not reopen a
    // completed session or clear the completion metadata of an exact plan.
    // Still validate the session so an empty page cannot silently succeed for
    // a retired or unknown session id.
    QSqlQuery session(database);
    session.prepare(QStringLiteral(
      "SELECT 1 FROM scan_discovery_sessions WHERE id=? AND state<>6 LIMIT 1"));
    session.bindValue(0, sessionId);
    if (!session.exec() || !session.next())
    {
      return failEnqueue(
        session.lastError().text().isEmpty()
          ? QStringLiteral("The journal discovery session is unavailable.")
          : session.lastError().text());
    }
  }
  else
  {
    QSqlQuery session(database);
    session.prepare(QStringLiteral(
      "UPDATE scan_discovery_sessions SET "
      "state = CASE WHEN state = 2 THEN 2 ELSE 3 END, coverage_state = 0, "
      "completed_ms = NULL, updated_ms = ?, error = '' WHERE id = ? AND state <> 6"));
    session.bindValue(0, nowMs());
    session.bindValue(1, sessionId);
    if (!session.exec() || session.numRowsAffected() != 1)
    {
      return failEnqueue(
        session.lastError().text().isEmpty()
          ? QStringLiteral("The journal discovery session is unavailable.")
          : session.lastError().text());
    }
  }
  // A newly queued journal record changes the candidate universe or its
  // tombstone set.  An open plan is dirtied only when INSERT OR IGNORE
  // actually admitted a new queue item; closed plans were rejected above and
  // duplicate journal replay must not dirty an already exact plan.
  if (insertedChanges > 0)
  {
    // A newly admitted row below the materialized cursor is a durable
    // obligation that was not covered by the previous proof.  Clear only
    // the affected volume witness and leave the applied queue cursor alone;
    // the next bounded page/replay must own the row before closure can be
    // considered again.
    QSqlQuery invalidateProof(database);
    invalidateProof.prepare(QStringLiteral(
      "UPDATE scan_discovery_journal_materialization_witness "
      "SET all_obligations_owned=0,updated_ms=? "
      "WHERE session_id=? AND volume_key=? AND all_obligations_owned=1 "
      "AND materialized_cursor_usn>?"));
    for (auto cursor = earliestInsertedUsnByVolume.cbegin();
         cursor != earliestInsertedUsnByVolume.cend(); ++cursor)
    {
      invalidateProof.bindValue(0, nowMs());
      invalidateProof.bindValue(1, sessionId);
      invalidateProof.bindValue(2, cursor.key());
      invalidateProof.bindValue(3, cursor.value());
      if (!invalidateProof.exec())
      {
        return failEnqueueQuery(invalidateProof);
      }
    }
    QSqlQuery plan(database);
    plan.prepare(QStringLiteral(
      "UPDATE scan_discovery_sessions SET candidate_plan_state=0, updated_ms=? "
      "WHERE id=? AND state<>6"));
    plan.bindValue(0, nowMs());
    plan.bindValue(1, sessionId);
    if (!plan.exec() || plan.numRowsAffected() != 1)
    {
      return failEnqueueQuery(plan);
    }
  }
  if (manageTransaction && !database.commit())
  {
    return failEnqueue(
      database.lastError().text().isEmpty()
        ? QStringLiteral("The journal change transaction could not be committed.")
        : database.lastError().text());
  }
  return true;
}

std::optional<JournalMaterializationWitness>
  DurableScanState::reserveJournalMaterializationWitness(
    QSqlDatabase& database,
    const qint64 sessionId,
    const QByteArray& volumeKey,
    const int generation,
    const quint64 authorizationEpoch,
    const QByteArray& configurationDigest,
    const QByteArray& volumeSerial,
    const QByteArray& journalId,
    const qint64 fixedFenceUsn,
    QString* errorMessage,
    const JournalMaterializationReservationFence* expectedVolume,
    bool* reservationDeferred)
{
  if (reservationDeferred != nullptr)
  {
    *reservationDeferred = false;
  }
  if (
    sessionId <= 0 || volumeKey.isEmpty() || generation <= 0 || configurationDigest.isEmpty()
    || !validIdentity(volumeSerial, 8) || journalId.isEmpty() || fixedFenceUsn < 0)
  {
    fail(QStringLiteral("The journal materialization witness identity is invalid."), errorMessage);
    return std::nullopt;
  }
  if (expectedVolume != nullptr
      && (expectedVolume->state < 0 || expectedVolume->state > 3
          || expectedVolume->cursorUsn < 0 || expectedVolume->fenceUsn < 0
          // fence_usn=0 is the schema's provisional/no-fence sentinel.  A
          // discovery volume can legitimately retain that sentinel while its
          // applied cursor is already nonzero during bootstrap.  Any concrete
          // fence must still be at or beyond the cursor, matching the durable
          // volume CHECK constraint.
          || (expectedVolume->fenceUsn != 0
              && expectedVolume->fenceUsn < expectedVolume->cursorUsn)))
  {
    fail(QStringLiteral("The journal materialization reservation snapshot is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto failWitness = [&](const QString& message)
    -> std::optional<JournalMaterializationWitness> {
    rollback(database, message, errorMessage);
    return std::nullopt;
  };

  QSqlQuery identity(database);
  if (!identity.prepare(QStringLiteral(
        "SELECT sessions.generation,sessions.authorization_epoch,"
        "sessions.configuration_digest,volumes.volume_serial,volumes.journal_id,"
        "volumes.journal_supported,volumes.cursor_usn,volumes.fence_usn,volumes.state "
        "FROM scan_discovery_sessions AS sessions "
        "JOIN scan_discovery_volumes AS volumes "
        "ON volumes.session_id=sessions.id AND volumes.volume_key=? "
        "WHERE sessions.id=? AND sessions.state NOT IN (5,6)")))
  {
    return failWitness(identity.lastError().text());
  }
  identity.bindValue(0, volumeKey);
  identity.bindValue(1, sessionId);
  if (!identity.exec() || !identity.next())
  {
    return failWitness(
      identity.lastError().text().isEmpty()
        ? QStringLiteral("The journal materialization session or volume was not found.")
        : identity.lastError().text());
  }
  const int storedGeneration = identity.value(0).toInt();
  const quint64 storedAuthorizationEpoch = identity.value(1).toULongLong();
  const QByteArray storedConfigurationDigest = identity.value(2).toByteArray();
  const QByteArray storedVolumeSerial = identity.value(3).toByteArray();
  const QByteArray storedJournalId = identity.value(4).toByteArray();
  const bool journalSupported = identity.value(5).toBool();
  const qint64 appliedCursorUsn = identity.value(6).toLongLong();
  const qint64 storedFenceUsn = identity.value(7).toLongLong();
  const int storedState = identity.value(8).toInt();
  identity.finish();
  if (
    storedGeneration != generation || storedAuthorizationEpoch != authorizationEpoch
    || storedConfigurationDigest != configurationDigest || !journalSupported
    || storedVolumeSerial != volumeSerial || storedJournalId != journalId)
  {
    return failWitness(QStringLiteral(
      "The journal materialization witness identity is stale or does not match the volume."));
  }
  if (expectedVolume != nullptr
      && (storedState != expectedVolume->state || appliedCursorUsn != expectedVolume->cursorUsn
          || storedFenceUsn != expectedVolume->fenceUsn))
  {
    if (reservationDeferred != nullptr)
    {
      *reservationDeferred = true;
    }
    return failWitness(QStringLiteral(
      "The journal materialization reservation snapshot changed before it could be committed."));
  }
  if (expectedVolume != nullptr && expectedVolume->requireTraversalDrained)
  {
    QSqlQuery traversal(database);
    traversal.prepare(QStringLiteral(
      "SELECT EXISTS(SELECT 1 FROM scan_discovery_dirs "
      "WHERE session_id=? AND volume_key=? AND state IN (0,1))"));
    traversal.bindValue(0, sessionId);
    traversal.bindValue(1, volumeKey);
    if (!traversal.exec() || !traversal.next())
    {
      return failWitness(traversal.lastError().text());
    }
    if (traversal.value(0).toBool())
    {
      if (reservationDeferred != nullptr)
      {
        *reservationDeferred = true;
      }
      return failWitness(QStringLiteral(
        "The journal materialization volume still has active traversal work."));
    }
  }
  if (fixedFenceUsn < appliedCursorUsn)
  {
    return failWitness(
      QStringLiteral("The journal materialization fence precedes the applied cursor."));
  }

  JournalMaterializationWitness requested{
    .sessionId = sessionId,
    .volumeKey = volumeKey,
    .generation = generation,
    .authorizationEpoch = authorizationEpoch,
    .configurationDigest = configurationDigest,
    .volumeSerial = volumeSerial,
    .journalId = journalId,
    .fixedFenceUsn = fixedFenceUsn,
    .initialCursorUsn = appliedCursorUsn,
    .materializedCursorUsn = appliedCursorUsn,
    .allObligationsOwned = true,
  };
  bool found = false;
  QString rowError;
  const auto existing = loadJournalMaterializationWitnessRow(
    database, sessionId, volumeKey, &rowError, &found);
  if (!rowError.isEmpty())
  {
    return failWitness(rowError);
  }
  if (found)
  {
    if (!existing.has_value() || !sameJournalMaterializationIdentity(*existing, requested))
    {
      return failWitness(
        QStringLiteral("The journal materialization witness cannot change its immutable identity."));
    }
    if (existing->materializedCursorUsn > existing->fixedFenceUsn)
    {
      return failWitness(QStringLiteral("The journal materialization cursor exceeds its fence."));
    }
    if (!database.commit())
    {
      return failWitness(database.lastError().text());
    }
    return existing;
  }

  // A pre-existing unapplied queue row before the first materialization
  // cursor is an ownership gap.  Refuse to create a witness that would make
  // a later bounded page appear complete while that row remains replayable.
  QSqlQuery stalePending(database);
  stalePending.prepare(QStringLiteral(
    "SELECT EXISTS(SELECT 1 FROM scan_change_queue INDEXED BY idx_scan_change_queue_pending "
    "WHERE session_id=? AND volume_key=? AND state=0 AND usn<?)"));
  stalePending.bindValue(0, sessionId);
  stalePending.bindValue(1, volumeKey);
  stalePending.bindValue(2, appliedCursorUsn);
  if (!stalePending.exec() || !stalePending.next())
  {
    return failWitness(stalePending.lastError().text());
  }
  if (stalePending.value(0).toBool())
  {
    return failWitness(
      QStringLiteral("An unapplied journal row precedes the materialization cursor."));
  }

  QSqlQuery insert(database);
  if (!insert.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_journal_materialization_witness("
        "session_id,volume_key,generation,authorization_epoch,configuration_digest,"
        "volume_serial,journal_id,fixed_fence_usn,initial_cursor_usn,"
        "materialized_cursor_usn,all_obligations_owned,created_ms,updated_ms) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)")))
  {
    return failWitness(insert.lastError().text());
  }
  const qint64 timestamp = nowMs();
  insert.bindValue(0, requested.sessionId);
  insert.bindValue(1, requested.volumeKey);
  insert.bindValue(2, requested.generation);
  insert.bindValue(3, requested.authorizationEpoch);
  insert.bindValue(4, requested.configurationDigest);
  insert.bindValue(5, requested.volumeSerial);
  insert.bindValue(6, requested.journalId);
  insert.bindValue(7, requested.fixedFenceUsn);
  insert.bindValue(8, requested.initialCursorUsn);
  insert.bindValue(9, requested.materializedCursorUsn);
  insert.bindValue(10, requested.allObligationsOwned ? 1 : 0);
  insert.bindValue(11, timestamp);
  insert.bindValue(12, timestamp);
  if (!insert.exec())
  {
    return failWitness(insert.lastError().text());
  }
  if (!database.commit())
  {
    return failWitness(database.lastError().text());
  }
  return requested;
}

std::optional<JournalMaterializationWitness>
  DurableScanState::loadJournalMaterializationWitness(
    const QSqlDatabase& database,
    const qint64 sessionId,
    const QByteArray& volumeKey,
    QString* errorMessage)
{
  if (sessionId <= 0 || volumeKey.isEmpty())
  {
    fail(QStringLiteral("The journal materialization witness lookup is invalid."), errorMessage);
    return std::nullopt;
  }
  return loadJournalMaterializationWitnessRow(database, sessionId, volumeKey, errorMessage);
}

std::optional<JournalMaterializationPageResult>
  DurableScanState::recordJournalMaterializationPage(
    QSqlDatabase& database,
    const JournalMaterializationWitness& expectedWitness,
    const qint64 fromUsnInclusive,
    const qint64 toUsnExclusive,
    const QVector<qint64>& queueIds,
    const QVector<JournalMaterializationDispositionRecord>& dispositions,
    QString* errorMessage,
    const bool manageTransaction)
{
  if (
    expectedWitness.sessionId <= 0 || expectedWitness.volumeKey.isEmpty()
    || expectedWitness.generation <= 0 || expectedWitness.configurationDigest.isEmpty()
    || !validIdentity(expectedWitness.volumeSerial, 8) || expectedWitness.journalId.isEmpty()
    || !validateJournalMaterializationWitness(expectedWitness, errorMessage)
    || fromUsnInclusive < 0
    || toUsnExclusive < fromUsnInclusive || toUsnExclusive > expectedWitness.fixedFenceUsn
    || queueIds.size() > kMaximumJournalPageRecords
    || dispositions.size() > kMaximumJournalPageRecords * 2)
  {
    fail(QStringLiteral("The journal materialization page is invalid."), errorMessage);
    return std::nullopt;
  }
  QSet<qint64> uniqueQueueIds;
  uniqueQueueIds.reserve(queueIds.size());
  for (const qint64 queueId : queueIds)
  {
    if (queueId <= 0 || uniqueQueueIds.contains(queueId))
    {
      fail(QStringLiteral("A journal materialization page contains duplicate queue ids."), errorMessage);
      return std::nullopt;
    }
    uniqueQueueIds.insert(queueId);
  }
  QSet<QString> uniqueDispositionKeys;
  QSet<qint64> dispositionQueueIds;
  uniqueDispositionKeys.reserve(dispositions.size());
  dispositionQueueIds.reserve(dispositions.size());
  for (const JournalMaterializationDispositionRecord& record : dispositions)
  {
    if (!validJournalMaterializationRecord(
          record, fromUsnInclusive, toUsnExclusive, errorMessage)
        || !uniqueQueueIds.contains(record.queueId))
    {
      if (errorMessage != nullptr && errorMessage->isEmpty())
      {
        *errorMessage = QStringLiteral(
          "A journal materialization disposition does not belong to the page.");
      }
      return std::nullopt;
    }
    const QString key = QStringLiteral("%1:%2:%3")
                          .arg(record.queueId)
                          .arg(static_cast<int>(record.operation))
                          .arg(QString::fromLatin1(record.pathKey.toHex()));
    if (uniqueDispositionKeys.contains(key))
    {
      fail(QStringLiteral("A journal materialization page contains duplicate dispositions."), errorMessage);
      return std::nullopt;
    }
    uniqueDispositionKeys.insert(key);
    dispositionQueueIds.insert(record.queueId);
  }
  if (dispositionQueueIds.size() != uniqueQueueIds.size())
  {
    fail(
      QStringLiteral("A journal materialization page does not own every queue row."),
      errorMessage);
    return std::nullopt;
  }
  if (manageTransaction && !database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto failPage = [&](const QString& message)
    -> std::optional<JournalMaterializationPageResult> {
    if (manageTransaction)
    {
      database.rollback();
    }
    fail(message, errorMessage);
    return std::nullopt;
  };

  QString witnessError;
  bool witnessFound = false;
  const auto currentWitness = loadJournalMaterializationWitnessRow(
    database,
    expectedWitness.sessionId,
    expectedWitness.volumeKey,
    &witnessError,
    &witnessFound);
  if (!witnessError.isEmpty() || !witnessFound || !currentWitness.has_value())
  {
    return failPage(
      witnessError.isEmpty()
        ? QStringLiteral("The journal materialization witness was not found.")
        : witnessError);
  }
  if (!sameJournalMaterializationIdentity(*currentWitness, expectedWitness))
  {
    return failPage(QStringLiteral("The journal materialization witness identity is stale."));
  }
  // The sidecar witness is immutable, but the owning session/volume can be
  // retired, reauthorized, or physically replaced after it was created.
  // Revalidate that live identity before accepting a page; otherwise a stale
  // writer could advance an old witness after a restartScope transition.
  QSqlQuery liveIdentity(database);
  liveIdentity.prepare(QStringLiteral(
    "SELECT sessions.generation,sessions.authorization_epoch,sessions.configuration_digest,"
    "volumes.volume_serial,volumes.journal_id,volumes.journal_supported "
    "FROM scan_discovery_sessions AS sessions "
    "JOIN scan_discovery_volumes AS volumes "
    "ON volumes.session_id=sessions.id AND volumes.volume_key=? "
    "WHERE sessions.id=? AND sessions.state NOT IN (5,6)"));
  liveIdentity.bindValue(0, expectedWitness.volumeKey);
  liveIdentity.bindValue(1, expectedWitness.sessionId);
  if (!liveIdentity.exec() || !liveIdentity.next())
  {
    return failPage(
      liveIdentity.lastError().text().isEmpty()
        ? QStringLiteral("The journal materialization session or volume disappeared.")
        : liveIdentity.lastError().text());
  }
  JournalMaterializationWitness live;
  live.sessionId = expectedWitness.sessionId;
  live.volumeKey = expectedWitness.volumeKey;
  live.generation = liveIdentity.value(0).toInt();
  live.authorizationEpoch = liveIdentity.value(1).toULongLong();
  live.configurationDigest = liveIdentity.value(2).toByteArray();
  live.volumeSerial = liveIdentity.value(3).toByteArray();
  live.journalId = liveIdentity.value(4).toByteArray();
  live.fixedFenceUsn = expectedWitness.fixedFenceUsn;
  live.initialCursorUsn = currentWitness->initialCursorUsn;
  if (!liveIdentity.value(5).toBool() || !sameJournalMaterializationIdentity(live, expectedWitness))
  {
    return failPage(QStringLiteral("The live journal materialization identity is stale."));
  }
  const qint64 currentCursor = currentWitness->materializedCursorUsn;
  if (fromUsnInclusive > currentCursor || (fromUsnInclusive < currentCursor && toUsnExclusive > currentCursor))
  {
    return failPage(QStringLiteral("The journal materialization page has a cursor gap or overlap."));
  }
  const bool idempotentReplay = toUsnExclusive <= currentCursor;

  QSqlQuery scratch(database);
  if (!scratch.exec(QStringLiteral(
        "CREATE TEMP TABLE IF NOT EXISTS dedup_journal_materialization_page_ids("
        "id INTEGER PRIMARY KEY) WITHOUT ROWID"))
      || !scratch.exec(QStringLiteral("DELETE FROM temp.dedup_journal_materialization_page_ids")))
  {
    return failPage(scratch.lastError().text());
  }
  for (qsizetype offset = 0; offset < queueIds.size(); offset += 256)
  {
    const qsizetype count = qMin<qsizetype>(256, queueIds.size() - offset);
    QStringList values;
    values.reserve(count);
    for (qsizetype index = 0; index < count; ++index)
    {
      values.push_back(QStringLiteral("(?)"));
    }
    QSqlQuery insertIds(database);
    if (!insertIds.prepare(
          QStringLiteral("INSERT INTO temp.dedup_journal_materialization_page_ids(id) VALUES")
          + values.join(QLatin1Char(','))))
    {
      return failPage(insertIds.lastError().text());
    }
    int bindIndex = 0;
    for (qsizetype index = 0; index < count; ++index)
    {
      insertIds.bindValue(bindIndex++, queueIds.at(offset + index));
    }
    if (!insertIds.exec())
    {
      return failPage(insertIds.lastError().text());
    }
  }

  QSqlQuery pageRows(database);
  pageRows.prepare(QStringLiteral(
    "SELECT COUNT(*) FROM temp.dedup_journal_materialization_page_ids AS ids "
    "JOIN scan_change_queue AS queue ON queue.id=ids.id "
    "WHERE queue.session_id=? AND queue.volume_key=? AND queue.usn>=? AND queue.usn<?"));
  pageRows.bindValue(0, expectedWitness.sessionId);
  pageRows.bindValue(1, expectedWitness.volumeKey);
  pageRows.bindValue(2, fromUsnInclusive);
  pageRows.bindValue(3, toUsnExclusive);
  if (!pageRows.exec() || !pageRows.next())
  {
    return failPage(pageRows.lastError().text());
  }
  if (pageRows.value(0).toLongLong() != queueIds.size())
  {
    return failPage(QStringLiteral("A journal materialization page contains a stale queue id."));
  }

  // The queue id is the durable identity of a change, while the disposition
  // carries a copied USN for bounded replay.  Validate that copied value
  // against the queue row before accepting the page; otherwise a stale
  // resolver could attach a valid disposition to the wrong USN interval and
  // still advance the materialization cursor.
  QSqlQuery queueUsn(database);
  if (!queueUsn.prepare(QStringLiteral(
        "SELECT usn,old_path_key,new_path_key FROM scan_change_queue "
        "WHERE id=? AND session_id=? AND volume_key=?")))
  {
    return failPage(queueUsn.lastError().text());
  }
  for (const JournalMaterializationDispositionRecord& record : std::as_const(dispositions))
  {
    queueUsn.bindValue(0, record.queueId);
    queueUsn.bindValue(1, expectedWitness.sessionId);
    queueUsn.bindValue(2, expectedWitness.volumeKey);
    if (!queueUsn.exec() || !queueUsn.next())
    {
      return failPage(
        queueUsn.lastError().text().isEmpty()
          ? QStringLiteral("A journal materialization disposition references a missing queue row.")
          : queueUsn.lastError().text());
    }
    if (queueUsn.value(0).toLongLong() != record.usn)
    {
      return failPage(QStringLiteral(
        "A journal materialization disposition USN does not match its queue row."));
    }
    if (record.disposition == JournalMaterializationDisposition::OwnedValidation
        || (record.disposition == JournalMaterializationDisposition::Ignored
            && record.operation == JournalMaterializationOperation::Irrelevant))
    {
      const QByteArray queueOldPathKey = queueUsn.value(1).toByteArray();
      const QByteArray queueNewPathKey = queueUsn.value(2).toByteArray();
      if (record.oldPathKey != queueOldPathKey || record.newPathKey != queueNewPathKey)
      {
        return failPage(QStringLiteral(
          "A journal materialization disposition path identity does not match its queue row."));
      }
    }
    queueUsn.finish();
  }

  QSqlQuery unowned(database);
  unowned.prepare(QStringLiteral(
    "SELECT EXISTS(SELECT 1 FROM scan_change_queue AS queue "
    "WHERE queue.session_id=? AND queue.volume_key=? AND queue.state=0 "
    "AND queue.usn>=? AND queue.usn<? AND NOT EXISTS("
    "SELECT 1 FROM temp.dedup_journal_materialization_page_ids AS ids "
    "WHERE ids.id=queue.id))"));
  unowned.bindValue(0, expectedWitness.sessionId);
  unowned.bindValue(1, expectedWitness.volumeKey);
  unowned.bindValue(2, fromUsnInclusive);
  unowned.bindValue(3, toUsnExclusive);
  if (!unowned.exec() || !unowned.next())
  {
    return failPage(unowned.lastError().text());
  }
  if (unowned.value(0).toBool())
  {
    return failPage(QStringLiteral(
      "A pending journal row in the materialization interval has no disposition."));
  }

  QSqlQuery normalCandidate(database);
  if (!normalCandidate.prepare(QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_files AS candidate "
        "JOIN scan_discovery_dirs AS directory "
        "ON directory.id=candidate.directory_id AND directory.session_id=candidate.session_id "
        "WHERE candidate.id=? AND candidate.session_id=? AND candidate.path_key=? "
        "AND candidate.volume_serial=? AND directory.volume_key=? "
        "AND directory.generation=? "
        "AND (? OR candidate.state IN (0,1))")))
  {
    return failPage(normalCandidate.lastError().text());
  }
  QSqlQuery journalCandidate(database);
  if (!journalCandidate.prepare(QStringLiteral(
        "SELECT COUNT(*) FROM scan_discovery_journal_candidates AS candidate "
        "WHERE candidate.id=? AND candidate.session_id=? AND candidate.generation=? "
        "AND candidate.volume_key=? AND candidate.volume_serial=? "
        "AND candidate.path_key=? AND candidate.source_usn=? AND candidate.operation=? "
        "AND (? OR candidate.state IN (0,1))")))
  {
    return failPage(journalCandidate.lastError().text());
  }
  for (const JournalMaterializationDispositionRecord& record : std::as_const(dispositions))
  {
    if (record.disposition != JournalMaterializationDisposition::OwnedValidation)
    {
      continue;
    }
    QSqlQuery& candidate =
      record.candidateKind == JournalMaterializationCandidateKind::JournalCandidateLane
        ? journalCandidate
        : normalCandidate;
    if (record.candidateKind == JournalMaterializationCandidateKind::JournalCandidateLane)
    {
      candidate.bindValue(0, record.candidateId);
      candidate.bindValue(1, expectedWitness.sessionId);
      candidate.bindValue(2, expectedWitness.generation);
      candidate.bindValue(3, expectedWitness.volumeKey);
      candidate.bindValue(4, expectedWitness.volumeSerial);
      candidate.bindValue(5, record.pathKey);
      candidate.bindValue(6, record.usn);
      candidate.bindValue(7, static_cast<int>(record.operation));
      candidate.bindValue(8, idempotentReplay ? 1 : 0);
    }
    else
    {
      candidate.bindValue(0, record.candidateId);
      candidate.bindValue(1, expectedWitness.sessionId);
      candidate.bindValue(2, record.pathKey);
      candidate.bindValue(3, expectedWitness.volumeSerial);
      candidate.bindValue(4, expectedWitness.volumeKey);
      candidate.bindValue(5, expectedWitness.generation);
      candidate.bindValue(6, idempotentReplay ? 1 : 0);
    }
    if (!candidate.exec() || !candidate.next())
    {
      return failPage(candidate.lastError().text());
    }
    if (candidate.value(0).toLongLong() != 1)
    {
      return failPage(QStringLiteral(
        "An owned journal materialization lacks a durable validation candidate."));
    }
    candidate.finish();
    QString lookupError;
    const std::optional<int> memberGeneration =
      DurableScanState::lookupCandidateMembershipPlanGeneration(
        database, expectedWitness.sessionId, record.pathKey, &lookupError);
    if (!memberGeneration.has_value())
    {
      return failPage(
        lookupError.isEmpty() ? QStringLiteral("Membership verification failed.") : lookupError);
    }
    if (*memberGeneration != expectedWitness.generation)
    {
      return failPage(QStringLiteral(
        "An owned journal materialization lacks a durable validation candidate."));
    }
  }

  qint64 dispositionsInserted = 0;
  for (qsizetype offset = 0; offset < dispositions.size(); offset += 64)
  {
    const qsizetype count = qMin<qsizetype>(64, dispositions.size() - offset);
    QStringList values;
    values.reserve(count);
    for (qsizetype index = 0; index < count; ++index)
    {
      values.push_back(QStringLiteral(
        "(?,?,?, ?,COALESCE(?,X''),?,?,?, ?,COALESCE(?,'') ,?,?)"));
    }
    QSqlQuery insert(database);
    if (!insert.prepare(
          QStringLiteral(
            "INSERT INTO scan_discovery_journal_materialization_dispositions("
            "session_id,volume_key,queue_id,usn,path_key,operation,disposition,candidate_id,"
            "candidate_kind,obligation,created_ms,updated_ms) VALUES")
          + values.join(QLatin1Char(','))
          + QStringLiteral(
              " ON CONFLICT(session_id,volume_key,queue_id,path_key,operation) DO NOTHING")))
    {
      return failPage(insert.lastError().text());
    }
    const qint64 timestamp = nowMs();
    int bindIndex = 0;
    for (qsizetype index = 0; index < count; ++index)
    {
      const auto& record = dispositions.at(offset + index);
      insert.bindValue(bindIndex++, expectedWitness.sessionId);
      insert.bindValue(bindIndex++, expectedWitness.volumeKey);
      insert.bindValue(bindIndex++, record.queueId);
      insert.bindValue(bindIndex++, record.usn);
      insert.bindValue(bindIndex++, record.pathKey);
      insert.bindValue(bindIndex++, static_cast<int>(record.operation));
      insert.bindValue(bindIndex++, static_cast<int>(record.disposition));
      insert.bindValue(bindIndex++, record.candidateId);
      insert.bindValue(
        bindIndex++,
        record.disposition == JournalMaterializationDisposition::OwnedValidation
          ? static_cast<int>(record.candidateKind)
          : static_cast<int>(JournalMaterializationCandidateKind::NormalDiscoveryFile));
      insert.bindValue(bindIndex++, record.obligation);
      insert.bindValue(bindIndex++, timestamp);
      insert.bindValue(bindIndex++, timestamp);
    }
    if (!insert.exec())
    {
      return failPage(insert.lastError().text());
    }
    dispositionsInserted += qMax<qint64>(0, insert.numRowsAffected());
  }

  QSqlQuery verifyDisposition(database);
  verifyDisposition.prepare(QStringLiteral(
    "SELECT d.usn,d.operation,d.disposition,d.candidate_id,d.candidate_kind,d.obligation "
    "FROM scan_discovery_journal_materialization_dispositions AS d "
    "WHERE d.session_id=? AND d.volume_key=? AND d.queue_id=? "
    "AND d.path_key=COALESCE(?,X'') "
    "AND d.operation=?"));
  for (const JournalMaterializationDispositionRecord& record : std::as_const(dispositions))
  {
    verifyDisposition.bindValue(0, expectedWitness.sessionId);
    verifyDisposition.bindValue(1, expectedWitness.volumeKey);
    verifyDisposition.bindValue(2, record.queueId);
    verifyDisposition.bindValue(3, record.pathKey);
    verifyDisposition.bindValue(4, static_cast<int>(record.operation));
    if (!verifyDisposition.exec() || !verifyDisposition.next())
    {
      return failPage(
        verifyDisposition.lastError().text().isEmpty()
          ? QStringLiteral("A journal materialization disposition was not retained.")
          : verifyDisposition.lastError().text());
    }
    if (
      verifyDisposition.value(0).toLongLong() != record.usn
      || verifyDisposition.value(1).toInt() != static_cast<int>(record.operation)
      || verifyDisposition.value(2).toInt() != static_cast<int>(record.disposition)
      || verifyDisposition.value(3).toLongLong() != record.candidateId
      || verifyDisposition.value(4).toInt()
           != (record.disposition == JournalMaterializationDisposition::OwnedValidation
                 ? static_cast<int>(record.candidateKind)
                 : static_cast<int>(JournalMaterializationCandidateKind::NormalDiscoveryFile))
      || verifyDisposition.value(5).toString() != record.obligation)
    {
      return failPage(QStringLiteral(
        "A journal materialization disposition conflicts with an existing obligation."));
    }
    verifyDisposition.finish();
  }

  QSqlQuery coverage(database);
  coverage.prepare(QStringLiteral(
    "SELECT COUNT(DISTINCT dispositions.queue_id) "
    "FROM temp.dedup_journal_materialization_page_ids AS ids "
    "JOIN scan_discovery_journal_materialization_dispositions AS dispositions "
    "ON dispositions.session_id=? AND dispositions.volume_key=? "
    "AND dispositions.queue_id=ids.id"));
  coverage.bindValue(0, expectedWitness.sessionId);
  coverage.bindValue(1, expectedWitness.volumeKey);
  if (!coverage.exec() || !coverage.next())
  {
    return failPage(coverage.lastError().text());
  }
  if (coverage.value(0).toLongLong() != queueIds.size())
  {
    return failPage(QStringLiteral(
      "A journal materialization page does not own every queue row."));
  }

  const bool pageProvesAllObligationsOwned = std::all_of(
    dispositions.cbegin(),
    dispositions.cend(),
    [](const JournalMaterializationDispositionRecord& record) {
      return record.disposition == JournalMaterializationDisposition::OwnedValidation
             || (record.disposition == JournalMaterializationDisposition::Ignored
                 && record.operation == JournalMaterializationOperation::Irrelevant);
    });
  const bool obligationsRemainOwned =
    currentWitness->allObligationsOwned && pageProvesAllObligationsOwned;
  JournalMaterializationWitness updated = *currentWitness;
  bool cursorAdvanced = false;
  if (!idempotentReplay)
  {
    QSqlQuery advance(database);
    advance.prepare(QStringLiteral(
      "UPDATE scan_discovery_journal_materialization_witness "
      "SET materialized_cursor_usn=?,all_obligations_owned=?,updated_ms=? "
      "WHERE session_id=? AND volume_key=? AND materialized_cursor_usn=? "
      "AND fixed_fence_usn>=?"));
    advance.bindValue(0, toUsnExclusive);
    advance.bindValue(1, obligationsRemainOwned ? 1 : 0);
    advance.bindValue(2, nowMs());
    advance.bindValue(3, expectedWitness.sessionId);
    advance.bindValue(4, expectedWitness.volumeKey);
    advance.bindValue(5, currentCursor);
    advance.bindValue(6, toUsnExclusive);
    if (!advance.exec() || advance.numRowsAffected() != 1)
    {
      return failPage(
        advance.lastError().text().isEmpty()
          ? QStringLiteral("The journal materialization cursor changed concurrently.")
          : advance.lastError().text());
    }
    updated.materializedCursorUsn = toUsnExclusive;
    updated.allObligationsOwned = obligationsRemainOwned;
    cursorAdvanced = true;
  }
  else if (currentWitness->allObligationsOwned && !pageProvesAllObligationsOwned)
  {
    QSqlQuery invalidate(database);
    invalidate.prepare(QStringLiteral(
      "UPDATE scan_discovery_journal_materialization_witness "
      "SET all_obligations_owned=0,updated_ms=? "
      "WHERE session_id=? AND volume_key=? AND all_obligations_owned=1"));
    invalidate.bindValue(0, nowMs());
    invalidate.bindValue(1, expectedWitness.sessionId);
    invalidate.bindValue(2, expectedWitness.volumeKey);
    if (!invalidate.exec() || invalidate.numRowsAffected() != 1)
    {
      return failPage(
        invalidate.lastError().text().isEmpty()
          ? QStringLiteral("The journal materialization proof changed concurrently.")
          : invalidate.lastError().text());
    }
    updated.allObligationsOwned = false;
  }
  if (manageTransaction && !database.commit())
  {
    rollback(database, database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  return JournalMaterializationPageResult{
    .witness = updated,
    .queueRowsOwned = queueIds.size(),
    .dispositionsInserted = dispositionsInserted,
    .cursorAdvanced = cursorAdvanced,
    .idempotentReplay = idempotentReplay,
  };
}

std::optional<JournalMaterializationPruneResult>
  DurableScanState::pruneJournalMaterializationDispositions(
    QSqlDatabase& database,
    const qint64 sessionId,
    const QByteArray& volumeKey,
    const qint64 beforeUsnExclusive,
    const int maximumRows,
    QString* errorMessage)
{
  if (
    sessionId <= 0 || volumeKey.isEmpty() || beforeUsnExclusive < 0 || maximumRows <= 0
    || maximumRows > kMaximumJournalPageRecords)
  {
    fail(QStringLiteral("The journal materialization prune request is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto failPrune = [&](const QString& message)
    -> std::optional<JournalMaterializationPruneResult> {
    database.rollback();
    fail(message, errorMessage);
    return std::nullopt;
  };

  QString witnessError;
  bool witnessFound = false;
  const auto witness = loadJournalMaterializationWitnessRow(
    database, sessionId, volumeKey, &witnessError, &witnessFound);
  if (!witnessError.isEmpty() || !witnessFound || !witness.has_value())
  {
    return failPrune(
      witnessError.isEmpty()
        ? QStringLiteral("The journal materialization witness was not found.")
        : witnessError);
  }
  if (beforeUsnExclusive > witness->materializedCursorUsn)
  {
    return failPrune(QStringLiteral(
      "The journal materialization prune boundary exceeds the materialized cursor."));
  }

  struct PruneKey final
  {
    qint64 queueId = 0;
    qint64 usn = 0;
    QByteArray pathKey;
    int operation = 0;
  };
  QVector<PruneKey> keys;
  QSqlQuery select(database);
  if (!select.prepare(QStringLiteral(
        "SELECT dispositions.queue_id,dispositions.usn,dispositions.path_key,"
        "dispositions.operation "
        "FROM scan_discovery_journal_materialization_dispositions AS dispositions "
        "WHERE dispositions.session_id=? AND dispositions.volume_key=? "
        "AND dispositions.usn<? AND NOT EXISTS("
        "SELECT 1 FROM scan_change_queue AS queue "
        "WHERE queue.id=dispositions.queue_id AND queue.session_id=dispositions.session_id "
        "AND queue.volume_key=dispositions.volume_key AND queue.state=0) "
        "ORDER BY dispositions.usn,dispositions.queue_id,dispositions.path_key,"
        "dispositions.operation LIMIT ?")))
  {
    return failPrune(select.lastError().text());
  }
  select.bindValue(0, sessionId);
  select.bindValue(1, volumeKey);
  select.bindValue(2, beforeUsnExclusive);
  select.bindValue(3, maximumRows);
  if (!select.exec())
  {
    return failPrune(select.lastError().text());
  }
  keys.reserve(maximumRows);
  while (select.next())
  {
    keys.push_back(PruneKey{
      .queueId = select.value(0).toLongLong(),
      .usn = select.value(1).toLongLong(),
      .pathKey = select.value(2).toByteArray(),
      .operation = select.value(3).toInt(),
    });
  }
  if (select.lastError().isValid())
  {
    return failPrune(select.lastError().text());
  }
  select.finish();

  QSqlQuery remove(database);
  if (!remove.prepare(QStringLiteral(
        "DELETE FROM scan_discovery_journal_materialization_dispositions "
        "WHERE session_id=? AND volume_key=? AND queue_id=? AND usn<? "
        "AND path_key=COALESCE(?,X'') AND operation=? AND NOT EXISTS("
        "SELECT 1 FROM scan_change_queue AS queue "
        "WHERE queue.id=scan_discovery_journal_materialization_dispositions.queue_id "
        "AND queue.session_id=scan_discovery_journal_materialization_dispositions.session_id "
        "AND queue.volume_key=scan_discovery_journal_materialization_dispositions.volume_key "
        "AND queue.state=0)")))
  {
    return failPrune(remove.lastError().text());
  }
  qint64 rowsPruned = 0;
  for (const PruneKey& key : std::as_const(keys))
  {
    remove.bindValue(0, sessionId);
    remove.bindValue(1, volumeKey);
    remove.bindValue(2, key.queueId);
    remove.bindValue(3, beforeUsnExclusive);
    remove.bindValue(4, key.pathKey);
    remove.bindValue(5, key.operation);
    if (!remove.exec())
    {
      return failPrune(remove.lastError().text());
    }
    rowsPruned += qMax<qint64>(0, remove.numRowsAffected());
    remove.finish();
  }

  QSqlQuery remaining(database);
  if (!remaining.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM "
        "scan_discovery_journal_materialization_dispositions AS dispositions "
        "WHERE dispositions.session_id=? AND dispositions.volume_key=? "
        "AND dispositions.usn<? AND NOT EXISTS("
        "SELECT 1 FROM scan_change_queue AS queue "
        "WHERE queue.id=dispositions.queue_id AND queue.session_id=dispositions.session_id "
        "AND queue.volume_key=dispositions.volume_key AND queue.state=0))")))
  {
    return failPrune(remaining.lastError().text());
  }
  remaining.bindValue(0, sessionId);
  remaining.bindValue(1, volumeKey);
  remaining.bindValue(2, beforeUsnExclusive);
  if (!remaining.exec() || !remaining.next())
  {
    return failPrune(remaining.lastError().text());
  }
  const bool moreRemaining = remaining.value(0).toBool();
  if (!database.commit())
  {
    return failPrune(database.lastError().text());
  }
  return JournalMaterializationPruneResult{
    .rowsPruned = rowsPruned,
    .moreRemaining = moreRemaining,
  };
}

std::optional<QVector<qint64>> DurableScanState::loadPendingJournalChangeIdsForPage(
  const QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& volumeKey,
  const qint64 fromUsnInclusive,
  const qint64 toUsnExclusive,
  QString* errorMessage)
{
  if (
    sessionId <= 0 || volumeKey.isEmpty() || fromUsnInclusive < 0
    || toUsnExclusive < fromUsnInclusive)
  {
    fail(QStringLiteral("The journal queue page range is invalid."), errorMessage);
    return std::nullopt;
  }

  // Ask SQLite for one extra row so an oversized interval is rejected rather
  // than quietly handing the caller an incomplete ownership set.  The
  // leading equality columns and the usn/id order match
  // idx_scan_change_queue_pending, so this remains bounded by the page cap
  // and never scans unrelated sessions, volumes, or terminal history.
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT id FROM scan_change_queue INDEXED BY idx_scan_change_queue_pending "
        "WHERE session_id=? AND volume_key=? AND state=0 "
        "AND usn>=? AND usn<? ORDER BY usn,id LIMIT ?")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, volumeKey);
  query.bindValue(2, fromUsnInclusive);
  query.bindValue(3, toUsnExclusive);
  query.bindValue(4, kMaximumJournalPageRecords + 1);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }

  QVector<qint64> result;
  result.reserve(kMaximumJournalPageRecords + 1);
  while (query.next())
  {
    result.push_back(query.value(0).toLongLong());
  }
  if (query.lastError().isValid())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  if (result.size() > kMaximumJournalPageRecords)
  {
    fail(QStringLiteral("The journal queue page exceeds the durable page limit."), errorMessage);
    return std::nullopt;
  }
  return result;
}

std::optional<QVector<JournalChangeDescriptor>>
  DurableScanState::loadJournalChangeDescriptorsForPage(
    const QSqlDatabase& database,
    const JournalMaterializationWitness& expectedWitness,
    const qint64 fromUsnInclusive,
    const qint64 toUsnExclusive,
    const int maximumCount,
    const bool includeTerminal,
    QString* errorMessage)
{
  if (
    !validateJournalMaterializationWitness(expectedWitness, errorMessage)
    || maximumCount <= 0 || maximumCount > kMaximumJournalPageRecords
    || fromUsnInclusive < 0 || toUsnExclusive < fromUsnInclusive
    || toUsnExclusive > expectedWitness.fixedFenceUsn)
  {
    fail(QStringLiteral("The journal descriptor page request is invalid."), errorMessage);
    return std::nullopt;
  }

  QString witnessError;
  bool witnessFound = false;
  const auto currentWitness = loadJournalMaterializationWitnessRow(
    database,
    expectedWitness.sessionId,
    expectedWitness.volumeKey,
    &witnessError,
    &witnessFound);
  if (!witnessError.isEmpty() || !witnessFound || !currentWitness.has_value())
  {
    fail(
      witnessError.isEmpty()
        ? QStringLiteral("The journal materialization witness was not found.")
        : witnessError,
      errorMessage);
    return std::nullopt;
  }
  if (!sameJournalMaterializationIdentity(*currentWitness, expectedWitness))
  {
    fail(QStringLiteral("The journal descriptor witness identity is stale."), errorMessage);
    return std::nullopt;
  }

  // Revalidate the live session/volume identity at read time.  A delayed
  // producer must not read queue descriptors from a retired or physically
  // replaced journal volume merely because its sidecar witness still exists.
  QSqlQuery liveIdentity(database);
  if (!liveIdentity.prepare(QStringLiteral(
        "SELECT sessions.generation,sessions.authorization_epoch,"
        "sessions.configuration_digest,volumes.volume_serial,volumes.journal_id,"
        "volumes.journal_supported "
        "FROM scan_discovery_sessions AS sessions "
        "JOIN scan_discovery_volumes AS volumes "
        "ON volumes.session_id=sessions.id AND volumes.volume_key=? "
        "WHERE sessions.id=? AND sessions.state NOT IN (5,6)")))
  {
    fail(liveIdentity.lastError().text(), errorMessage);
    return std::nullopt;
  }
  liveIdentity.bindValue(0, expectedWitness.volumeKey);
  liveIdentity.bindValue(1, expectedWitness.sessionId);
  if (!liveIdentity.exec() || !liveIdentity.next())
  {
    fail(
      liveIdentity.lastError().text().isEmpty()
        ? QStringLiteral("The journal descriptor session or volume disappeared.")
        : liveIdentity.lastError().text(),
      errorMessage);
    return std::nullopt;
  }
  JournalMaterializationWitness live;
  live.sessionId = expectedWitness.sessionId;
  live.volumeKey = expectedWitness.volumeKey;
  live.generation = liveIdentity.value(0).toInt();
  live.authorizationEpoch = liveIdentity.value(1).toULongLong();
  live.configurationDigest = liveIdentity.value(2).toByteArray();
  live.volumeSerial = liveIdentity.value(3).toByteArray();
  live.journalId = liveIdentity.value(4).toByteArray();
  live.fixedFenceUsn = expectedWitness.fixedFenceUsn;
  live.initialCursorUsn = currentWitness->initialCursorUsn;
  if (!liveIdentity.value(5).toBool() || !sameJournalMaterializationIdentity(live, expectedWitness))
  {
    fail(QStringLiteral("The live journal descriptor identity is stale."), errorMessage);
    return std::nullopt;
  }

  // Keep this SELECT active until all state-partitioned queue reads finish.
  // SQLite then keeps the session/volume identity read snapshot open while
  // the bounded replay queries are merged below; do not finish it between
  // partitions or a writer could make one replay page observe mixed identity.
  QVector<JournalChangeDescriptor> descriptors;
  descriptors.reserve(maximumCount);

  // The queue index is state-partitioned.  Keeping one equality-bound query
  // per state lets SQLite satisfy both ORDER BY columns from
  // idx_scan_change_queue_pending.  A single `state IN (...)` query can lose
  // that ordering and build a temp B-tree before LIMIT, which makes replay
  // proportional to all terminal history rather than the bounded page.
  const QVector<int> states = includeTerminal
    ? QVector<int>{
        static_cast<int>(DiscoveryChangeState::Pending),
        static_cast<int>(DiscoveryChangeState::Applied),
        static_cast<int>(DiscoveryChangeState::Rejected)}
    : QVector<int>{static_cast<int>(DiscoveryChangeState::Pending)};
  int remaining = maximumCount;
  for (const int state : states)
  {
    QSqlQuery query(database);
    if (!query.prepare(QStringLiteral(
          "SELECT id,usn,reason_mask,file_id,parent_file_id,old_path_key,new_path_key,"
          "change_kind,state FROM scan_change_queue INDEXED BY idx_scan_change_queue_pending "
          "WHERE session_id=? AND volume_key=? AND state=? AND usn>=? AND usn<? "
          "ORDER BY usn,id LIMIT ?")))
    {
      fail(query.lastError().text(), errorMessage);
      return std::nullopt;
    }
    query.bindValue(0, expectedWitness.sessionId);
    query.bindValue(1, expectedWitness.volumeKey);
    query.bindValue(2, state);
    query.bindValue(3, fromUsnInclusive);
    query.bindValue(4, toUsnExclusive);
    // The extra row is a fail-closed overflow probe.  When earlier state
    // partitions already consumed part of the page, only the remaining
    // capacity plus one row is needed to detect aggregate overflow.
    query.bindValue(5, remaining + 1);
    if (!query.exec())
    {
      fail(query.lastError().text(), errorMessage);
      return std::nullopt;
    }

    int stateCount = 0;
    while (query.next())
    {
      if (stateCount >= remaining)
      {
        fail(
          QStringLiteral("The journal descriptor page exceeds the durable page limit."),
          errorMessage);
        return std::nullopt;
      }
      const qint64 id = query.value(0).toLongLong();
      const qint64 usn = query.value(1).toLongLong();
      const qint64 reasonMask = query.value(2).toLongLong();
      const QByteArray fileId = query.value(3).toByteArray();
      const QByteArray parentFileId = query.value(4).toByteArray();
      const int changeKind = query.value(7).toInt();
      const int rowState = query.value(8).toInt();
      if (
        id <= 0 || usn < fromUsnInclusive || usn >= toUsnExclusive || reasonMask < 0
        || !validIdentity(fileId, 16) || !validIdentity(parentFileId, 16)
        || changeKind < 0 || changeKind > 4
        || rowState < static_cast<int>(DiscoveryChangeState::Pending)
        || rowState > static_cast<int>(DiscoveryChangeState::Rejected)
        || rowState != state)
      {
        fail(QStringLiteral("The journal descriptor row is malformed."), errorMessage);
        return std::nullopt;
      }
      JournalChangeDescriptor descriptor;
      descriptor.id = id;
      descriptor.change.volumeKey = expectedWitness.volumeKey;
      descriptor.change.usn = usn;
      descriptor.change.reasonMask = reasonMask;
      descriptor.change.fileId = fileId;
      descriptor.change.parentFileId = parentFileId;
      descriptor.change.oldPathKey = query.value(5).toByteArray();
      descriptor.change.newPathKey = query.value(6).toByteArray();
      descriptor.change.changeKind = changeKind;
      descriptor.state = static_cast<DiscoveryChangeState>(rowState);
      descriptors.push_back(std::move(descriptor));
      ++stateCount;
    }
    if (query.lastError().isValid())
    {
      fail(query.lastError().text(), errorMessage);
      return std::nullopt;
    }
    remaining -= stateCount;
  }

  std::sort(
    descriptors.begin(),
    descriptors.end(),
    [](const JournalChangeDescriptor& lhs, const JournalChangeDescriptor& rhs) {
      if (lhs.change.usn != rhs.change.usn)
      {
        return lhs.change.usn < rhs.change.usn;
      }
      return lhs.id < rhs.id;
    });
  return descriptors;
}

std::optional<bool> DurableScanState::hasActiveNormalJournalPathOwner(
  QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  const JournalCandidateRecord& candidate,
  QString* errorMessage)
{
  if (sessionId <= 0 || expectedIdentity.generation <= 0 || candidate.pathKey.isEmpty())
  {
    fail(QStringLiteral("The journal ownership lookup identity is invalid."), errorMessage);
    return std::nullopt;
  }
  // Full-path rows live behind partial indexes.  Spell out their complete
  // predicate so SQLite cannot scan the whole session instead.
  const QString fullPathPredicate =
    QStringLiteral(" AND leaf_key IS NULL AND path_key IS NOT NULL AND length(path_key)>0");
  QSqlQuery fullPath(database);
  if (!fullPath.prepare(QStringLiteral(
        "SELECT 1 FROM scan_discovery_files WHERE session_id=? AND path_key=? "
        "AND state IN (0,1)%1 UNION ALL "
        "SELECT 1 FROM scan_discovery_file_spool WHERE session_id=? AND entry_kind=1 AND entry_key=? "
        "LIMIT 1")
          .arg(fullPathPredicate)))
  {
    fail(fullPath, errorMessage);
    return std::nullopt;
  }
  fullPath.bindValue(0, sessionId);
  fullPath.bindValue(1, candidate.pathKey);
  fullPath.bindValue(2, sessionId);
  fullPath.bindValue(3, candidate.pathKey);
  if (!fullPath.exec())
  {
    fail(fullPath, errorMessage);
    return std::nullopt;
  }
  if (fullPath.next())
  {
    return true;
  }
  if (fullPath.lastError().isValid())
  {
    fail(fullPath, errorMessage);
    return std::nullopt;
  }
  fullPath.finish();
  const auto leafName = compactDiscoveryLeafName(QStringView(candidate.relativePath));
  const auto leafKey = leafName ? compactDiscoveryLeafKey(QStringView(*leafName)) : std::nullopt;
  QString parentPath = QDir::fromNativeSeparators(candidate.path);
  const qsizetype separator = parentPath.lastIndexOf(QLatin1Char('/'));
  if (!leafName || !leafKey || separator < 0)
  {
    fail(QStringLiteral("The compact journal ownership locator is invalid."), errorMessage);
    return std::nullopt;
  }
  parentPath.truncate(separator + 1);
  const auto parentKey = binaryPathKeyForDatabase(QStringView(parentPath));
  if (!parentKey)
  {
    fail(QStringLiteral("The compact journal parent locator is invalid."), errorMessage);
    return std::nullopt;
  }
  const QString relative = QDir::fromNativeSeparators(candidate.relativePath);
  const bool rootChild = !relative.contains(QLatin1Char('/'));
  QSqlQuery parent(database);
  if (!parent.prepare(QStringLiteral(
        "SELECT id FROM scan_discovery_dirs WHERE session_id=? AND scope_ordinal=? "
        "AND generation=? AND relative_path_key IN (?,?)")))
  {
    fail(parent, errorMessage);
    return std::nullopt;
  }
  parent.bindValue(0, sessionId);
  parent.bindValue(1, candidate.scopeOrdinal);
  parent.bindValue(2, expectedIdentity.generation);
  parent.bindValue(3, *parentKey);
  parent.bindValue(4, rootChild ? QByteArray(1, '\0') : *parentKey);
  if (!parent.exec())
  {
    fail(parent, errorMessage);
    return std::nullopt;
  }
  QSqlQuery leaf(database);
  if (!leaf.prepare(QStringLiteral(
        "SELECT 1 FROM scan_discovery_files "
        "WHERE session_id=? AND directory_id=? AND leaf_key=? "
        "AND leaf_key IS NOT NULL AND length(leaf_key)>0 AND state IN (0,1) "
        "UNION ALL SELECT 1 FROM scan_discovery_file_spool "
        "WHERE session_id=? AND directory_id=? AND entry_kind=0 AND entry_key=? LIMIT 1")))
  {
    fail(leaf, errorMessage);
    return std::nullopt;
  }
  while (parent.next())
  {
    leaf.bindValue(0, sessionId);
    leaf.bindValue(1, parent.value(0));
    leaf.bindValue(2, *leafKey);
    leaf.bindValue(3, sessionId);
    leaf.bindValue(4, parent.value(0));
    leaf.bindValue(5, *leafKey);
    if (!leaf.exec())
    {
      fail(leaf, errorMessage);
      return std::nullopt;
    }
    if (leaf.next())
    {
      return true;
    }
    if (leaf.lastError().isValid())
    {
      fail(leaf, errorMessage);
      return std::nullopt;
    }
    leaf.finish();
  }
  if (parent.lastError().isValid())
  {
    fail(parent, errorMessage);
    return std::nullopt;
  }
  return false;
}

bool DurableScanState::admitJournalCandidates(
  QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  const qint64 admissionScanRunId,
  const QString& operationId,
  const QVector<JournalCandidateRecord>& candidates,
  JournalCandidateAdmissionResult* result,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (result != nullptr)
  {
    *result = {};
  }
  if (candidates.size() > kMaximumJournalPageRecords)
  {
    return fail(QStringLiteral("The journal candidate admission page exceeds the durable page limit."), errorMessage);
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const auto failAdmission = [&](const QString& message) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(message, errorMessage);
  };
  if (!verifyJournalCandidatePlanIdentity(database, sessionId, expectedIdentity, errorMessage))
  {
    if (manageTransaction)
    {
      database.rollback();
    }
    return false;
  }
  if (candidates.isEmpty())
  {
    if (manageTransaction && !database.commit())
    {
      return fail(database.lastError().text(), errorMessage);
    }
    return true;
  }

  QVector<QByteArray> membershipKeys;
  membershipKeys.reserve(candidates.size());
  QSet<QByteArray> uniqueMembershipKeys;
  QSqlQuery replayExisting(database);
  if (!replayExisting.prepare(
        QStringLiteral("SELECT %1 FROM scan_discovery_journal_candidates "
                       "WHERE session_id=? AND generation=? AND volume_key=? "
                       "AND source_usn=? AND operation=? AND path_key=?")
          .arg(journalCandidateSelectColumns())))
  {
    return failAdmission(replayExisting.lastError().text());
  }
  for (const JournalCandidateRecord& input : candidates)
  {
    if (!validateJournalCandidateInput(
          input, sessionId, expectedIdentity, admissionScanRunId, operationId, errorMessage))
    {
      if (manageTransaction)
      {
        database.rollback();
      }
      return false;
    }
    QSqlQuery volume(database);
    if (!volume.prepare(QStringLiteral(
          "SELECT volume_serial FROM scan_discovery_volumes "
          "WHERE session_id=? AND volume_key=? AND journal_supported=1")))
    {
      return failAdmission(volume.lastError().text());
    }
    volume.bindValue(0, sessionId);
    volume.bindValue(1, input.volumeKey);
    if (!volume.exec() || !volume.next())
    {
      return failAdmission(
        volume.lastError().text().isEmpty()
          ? QStringLiteral("The journal candidate volume is not part of this scan plan.")
          : volume.lastError().text());
    }
    if (volume.value(0).toByteArray() != input.volumeSerial)
    {
      return failAdmission(QStringLiteral("The journal candidate volume identity is stale."));
    }
    QSqlQuery scope(database);
    if (!scope.prepare(QStringLiteral(
          "SELECT EXISTS(SELECT 1 FROM scan_discovery_scopes "
          "WHERE session_id=? AND scope_kind=0 AND enabled=1 "
          "AND ordinal=? AND volume_key=?)")))
    {
      return failAdmission(scope.lastError().text());
    }
    scope.bindValue(0, sessionId);
    scope.bindValue(1, input.scopeOrdinal);
    scope.bindValue(2, input.volumeKey);
    if (!scope.exec() || !scope.next())
    {
      return failAdmission(scope.lastError().text());
    }
    if (!scope.value(0).toBool())
    {
      return failAdmission(QStringLiteral("The journal candidate scope is not enabled."));
    }

    JournalCandidateRecord normalized = input;
    normalized.id = 0;
    normalized.sessionId = sessionId;
    normalized.generation = expectedIdentity.generation;
    normalized.admissionScanRunId = admissionScanRunId;
    normalized.operationId = operationId;
    replayExisting.bindValue(0, sessionId);
    replayExisting.bindValue(1, expectedIdentity.generation);
    replayExisting.bindValue(2, input.volumeKey);
    replayExisting.bindValue(3, input.sourceUsn);
    replayExisting.bindValue(4, static_cast<int>(input.operation));
    replayExisting.bindValue(5, input.pathKey);
    if (!replayExisting.exec())
    {
      return failAdmission(replayExisting.lastError().text());
    }
    bool sameEventReplay = false;
    bool activeEventReplay = false;
    if (replayExisting.next())
    {
      const JournalCandidateRecord previous = journalCandidateFromQuery(replayExisting);
      if (!sameJournalCandidateImmutableMetadata(previous, normalized))
      {
        replayExisting.finish();
        if (result != nullptr)
        {
          result->outcome = JournalCandidateAdmissionOutcome::Conflict;
          result->conflictingPathKeys.push_back(input.pathKey);
        }
        return failAdmission(
          QStringLiteral("A journal candidate event was replayed with different immutable metadata."));
      }
      sameEventReplay = true;
      activeEventReplay = previous.state == JournalCandidateState::Pending
        || previous.state == JournalCandidateState::Leased;
    }
    replayExisting.finish();

    // Membership records the unique scan plan, not an active validation owner.
    // A later journal event for a completed path needs a fresh validation while
    // retaining its original membership (and unique checked count). Only live
    // normal/spooled work or another active journal event may block admission.
    const auto normalOwner = hasActiveNormalJournalPathOwner(
      database, sessionId, expectedIdentity, input, errorMessage);
    if (!normalOwner.has_value())
    {
      return failAdmission(errorMessage != nullptr ? *errorMessage : QStringLiteral("The normal path owner lookup failed."));
    }
    // A retry of an active journal event still owns the path and cannot be
    // allowed to coexist with a normal/spooled owner.  A terminal historical
    // journal row is only an idempotent receipt and need not reacquire that
    // path owner, so preserve the replay fast path for terminal states.
    if (*normalOwner && (!sameEventReplay || activeEventReplay))
    {
      if (result != nullptr)
      {
        result->outcome = JournalCandidateAdmissionOutcome::Conflict;
        result->conflictingPathKeys.push_back(input.pathKey);
      }
      return failAdmission(
        QStringLiteral("A journal candidate path is already owned by normal discovery work."));
    }
    if (!uniqueMembershipKeys.contains(input.pathKey))
    {
      uniqueMembershipKeys.insert(input.pathKey);
      membershipKeys.push_back(input.pathKey);
    }
  }

  qint64 insertedMembership = 0;
  if (!registerDiscoveryCandidatePathKeysInTransaction(
        database, sessionId, membershipKeys, &insertedMembership, errorMessage))
  {
    if (manageTransaction)
    {
      database.rollback();
    }
    return false;
  }

  QSqlQuery existing(database);
  if (!existing.prepare(
        QStringLiteral("SELECT %1 FROM scan_discovery_journal_candidates "
                       "WHERE session_id=? AND generation=? AND volume_key=? "
                       "AND source_usn=? AND operation=? AND path_key=?")
          .arg(journalCandidateSelectColumns())))
  {
    return failAdmission(existing.lastError().text());
  }
  QSqlQuery active(database);
  if (!active.prepare(QStringLiteral(
        "SELECT path_key FROM scan_discovery_journal_candidates "
        "WHERE session_id=? AND generation=? AND path_key=? AND state IN (0,1)")))
  {
    return failAdmission(active.lastError().text());
  }
  QSqlQuery insert(database);
  if (!insert.prepare(QStringLiteral(
        "INSERT INTO scan_discovery_journal_candidates ("
        "session_id,generation,scope_ordinal,volume_key,path,path_key,relative_path,"
        "volume_serial,file_id,parent_volume_serial,parent_file_id,media_type,size_bytes,"
        "file_created_ms,file_modified_ms,file_accessed_ms,attributes,source_usn,operation,"
        "admission_scan_run_id,operation_id,state,lease_run_id,lease_token,error,created_ms,updated_ms) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")))
  {
    return failAdmission(insert.lastError().text());
  }

  qint64 insertedRows = 0;
  bool sawReplay = false;
  for (const JournalCandidateRecord& input : candidates)
  {
    JournalCandidateRecord normalized = input;
    normalized.id = 0;
    normalized.sessionId = sessionId;
    normalized.generation = expectedIdentity.generation;
    normalized.admissionScanRunId = admissionScanRunId;
    normalized.operationId = operationId;
    existing.bindValue(0, sessionId);
    existing.bindValue(1, expectedIdentity.generation);
    existing.bindValue(2, input.volumeKey);
    existing.bindValue(3, input.sourceUsn);
    existing.bindValue(4, static_cast<int>(input.operation));
    existing.bindValue(5, input.pathKey);
    if (!existing.exec())
    {
      return failAdmission(existing.lastError().text());
    }
    if (existing.next())
    {
      const JournalCandidateRecord previous = journalCandidateFromQuery(existing);
      existing.finish();
      if (!sameJournalCandidateImmutableMetadata(previous, normalized))
      {
        if (result != nullptr)
        {
          result->outcome = JournalCandidateAdmissionOutcome::Conflict;
          result->conflictingPathKeys.push_back(input.pathKey);
        }
        return failAdmission(QStringLiteral(
          "A journal candidate event was replayed with different immutable metadata."));
      }
      if (result != nullptr)
      {
        result->admittedIds.push_back(previous.id);
        result->idempotentReplay = true;
      }
      sawReplay = true;
      continue;
    }
    existing.finish();
    active.bindValue(0, sessionId);
    active.bindValue(1, expectedIdentity.generation);
    active.bindValue(2, input.pathKey);
    if (!active.exec())
    {
      return failAdmission(active.lastError().text());
    }
    if (active.next())
    {
      active.finish();
      if (result != nullptr)
      {
        result->outcome = JournalCandidateAdmissionOutcome::Conflict;
        result->conflictingPathKeys.push_back(input.pathKey);
      }
      return failAdmission(QStringLiteral(
        "A journal candidate path is already owned by another active event."));
    }
    active.finish();
    const qint64 timestamp = nowMs();
    insert.bindValue(0, sessionId);
    insert.bindValue(1, expectedIdentity.generation);
    insert.bindValue(2, input.scopeOrdinal);
    insert.bindValue(3, input.volumeKey);
    insert.bindValue(4, input.path);
    insert.bindValue(5, input.pathKey);
    insert.bindValue(6, input.relativePath);
    insert.bindValue(7, input.volumeSerial);
    insert.bindValue(8, input.fileId);
    insert.bindValue(9, input.parentVolumeSerial);
    insert.bindValue(10, input.parentFileId);
    insert.bindValue(11, static_cast<int>(input.mediaType));
    insert.bindValue(12, input.sizeBytes);
    insert.bindValue(13, input.fileCreatedMs);
    insert.bindValue(14, input.fileModifiedMs);
    insert.bindValue(15, input.fileAccessedMs);
    insert.bindValue(16, input.attributes);
    insert.bindValue(17, input.sourceUsn);
    insert.bindValue(18, static_cast<int>(input.operation));
    insert.bindValue(19, admissionScanRunId);
    insert.bindValue(20, operationId);
    insert.bindValue(21, static_cast<int>(JournalCandidateState::Pending));
    insert.bindValue(22, 0);
    insert.bindValue(23, QVariant());
    insert.bindValue(24, QStringLiteral(""));
    insert.bindValue(25, timestamp);
    insert.bindValue(26, timestamp);
    if (!insert.exec())
    {
      return failAdmission(insert.lastError().text());
    }
    const qint64 id = insert.lastInsertId().toLongLong();
    if (id <= 0)
    {
      return failAdmission(QStringLiteral("The journal candidate row did not receive an ID."));
    }
    ++insertedRows;
    if (result != nullptr)
    {
      result->admittedIds.push_back(id);
    }
    insert.finish();
  }
  if (result != nullptr)
  {
    result->insertedCount = insertedRows;
    result->idempotentReplay = sawReplay;
    if (insertedRows == 0 && sawReplay)
    {
      result->outcome = JournalCandidateAdmissionOutcome::IdempotentReplay;
    }
  }
  if (manageTransaction && !database.commit())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  return true;
}

std::optional<JournalCandidateRecord> DurableScanState::findJournalCandidateByEvent(
  QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  const QByteArray& volumeKey,
  const qint64 sourceUsn,
  const JournalMaterializationOperation operation,
  const QByteArray& pathKey,
  QString* errorMessage)
{
  if (sourceUsn < 0 || volumeKey.isEmpty() || pathKey.isEmpty()
      || !validJournalCandidateOperation(operation))
  {
    fail(QStringLiteral("The journal candidate event key is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!verifyJournalCandidatePlanIdentity(database, sessionId, expectedIdentity, errorMessage))
  {
    return std::nullopt;
  }

  QSqlQuery query(database);
  if (!query.prepare(
        QStringLiteral("SELECT %1 FROM scan_discovery_journal_candidates "
                       "WHERE session_id=? AND generation=? AND volume_key=? "
                       "AND source_usn=? AND operation=? AND path_key=? LIMIT 1")
          .arg(journalCandidateSelectColumns())))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, sessionId);
  query.bindValue(1, expectedIdentity.generation);
  query.bindValue(2, volumeKey);
  query.bindValue(3, sourceUsn);
  query.bindValue(4, static_cast<int>(operation));
  query.bindValue(5, pathKey);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  if (!query.next())
  {
    if (query.lastError().isValid())
    {
      fail(query, errorMessage);
    }
    return std::nullopt;
  }
  return journalCandidateFromQuery(query);
}

std::optional<JournalCandidateLeaseResult> DurableScanState::leaseJournalCandidates(
  QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  const qint64 currentLeaseRunId,
  const QByteArray& currentLeaseToken,
  const int maximumCount,
  const QVector<qint64>& candidateIds,
  QString* errorMessage)
{
  if (maximumCount < 1 || maximumCount > kMaximumJournalPageRecords || currentLeaseRunId <= 0
      || currentLeaseToken.isEmpty() || candidateIds.size() > maximumCount)
  {
    fail(QStringLiteral("The journal candidate lease request is invalid."), errorMessage);
    return std::nullopt;
  }
  QSet<qint64> uniqueIds;
  for (const qint64 id : candidateIds)
  {
    if (id <= 0 || uniqueIds.contains(id))
    {
      fail(QStringLiteral("The journal candidate lease ID list is invalid."), errorMessage);
      return std::nullopt;
    }
    uniqueIds.insert(id);
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto failLease = [&](const QString& message) -> std::optional<JournalCandidateLeaseResult> {
    database.rollback();
    fail(message, errorMessage);
    return std::nullopt;
  };
  if (!verifyJournalCandidatePlanIdentity(database, sessionId, expectedIdentity, errorMessage))
  {
    database.rollback();
    return std::nullopt;
  }
  const QString selectColumns = journalCandidateSelectColumns();
  QVector<JournalCandidateRecord> candidates;
  QSqlQuery select(database);
  if (candidateIds.isEmpty())
  {
    if (!select.prepare(
          QStringLiteral("SELECT %1 FROM scan_discovery_journal_candidates "
                         "WHERE session_id=? AND generation=? AND state=0 "
                         "ORDER BY source_usn,id LIMIT ?")
            .arg(selectColumns)))
    {
      return failLease(select.lastError().text());
    }
    select.bindValue(0, sessionId);
    select.bindValue(1, expectedIdentity.generation);
    select.bindValue(2, maximumCount);
    if (!select.exec())
    {
      return failLease(select.lastError().text());
    }
    while (select.next())
    {
      candidates.push_back(journalCandidateFromQuery(select));
    }
    if (select.lastError().isValid())
    {
      return failLease(select.lastError().text());
    }
  }
  else
  {
    if (!select.prepare(
          QStringLiteral("SELECT %1 FROM scan_discovery_journal_candidates "
                         "WHERE id=? AND session_id=? AND generation=? AND state=0")
            .arg(selectColumns)))
    {
      return failLease(select.lastError().text());
    }
    for (const qint64 id : candidateIds)
    {
      select.bindValue(0, id);
      select.bindValue(1, sessionId);
      select.bindValue(2, expectedIdentity.generation);
      if (!select.exec())
      {
        return failLease(select.lastError().text());
      }
      if (!select.next())
      {
        return failLease(QStringLiteral(
          "A requested journal candidate is no longer pending for this plan."));
      }
      candidates.push_back(journalCandidateFromQuery(select));
      select.finish();
    }
  }

  QVector<QByteArray> leasedPathKeys;
  leasedPathKeys.reserve(candidates.size());
  for (const JournalCandidateRecord& candidate : std::as_const(candidates))
  {
    leasedPathKeys.push_back(candidate.pathKey);
  }
  const auto membershipHints = loadCheckedGenerationLeaseHints(
    database, sessionId, expectedIdentity.generation, leasedPathKeys, errorMessage);
  if (!membershipHints.has_value())
  {
    return failLease(
      errorMessage != nullptr && !errorMessage->isEmpty()
        ? *errorMessage
        : QStringLiteral("The journal candidate membership hints could not be loaded."));
  }
  for (JournalCandidateRecord& candidate : candidates)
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

  QSqlQuery update(database);
  if (!update.prepare(QStringLiteral(
        "UPDATE scan_discovery_journal_candidates SET state=?,lease_run_id=?,lease_token=?,"
        "updated_ms=? WHERE id=? AND session_id=? AND generation=? AND state=0")))
  {
    return failLease(update.lastError().text());
  }
  const qint64 timestamp = nowMs();
  for (JournalCandidateRecord& candidate : candidates)
  {
    update.bindValue(0, static_cast<int>(JournalCandidateState::Leased));
    update.bindValue(1, currentLeaseRunId);
    update.bindValue(2, currentLeaseToken);
    update.bindValue(3, timestamp);
    update.bindValue(4, candidate.id);
    update.bindValue(5, sessionId);
    update.bindValue(6, expectedIdentity.generation);
    if (!update.exec() || update.numRowsAffected() != 1)
    {
      return failLease(
        update.lastError().text().isEmpty() ? QStringLiteral("The journal candidate lease was lost.")
                                            : update.lastError().text());
    }
    candidate.state = JournalCandidateState::Leased;
    candidate.leaseRunId = currentLeaseRunId;
    candidate.leaseToken = currentLeaseToken;
  }

  // Stage rows can be written immediately after this transaction returns.
  // Install the marker before handing the exact lease to the worker so crash
  // recovery can discard an unfinished journal stage instead of promoting it
  // as an ordinary partial scan.
  if (!candidates.isEmpty()
      && !markJournalStageRunInTransaction(
        database,
        currentLeaseRunId,
        sessionId,
        expectedIdentity.generation,
        currentLeaseRunId,
        currentLeaseToken,
        errorMessage))
  {
    return failLease(errorMessage != nullptr && !errorMessage->isEmpty()
                       ? *errorMessage
                       : QStringLiteral("The journal stage-run marker could not be recorded."));
  }
  QSqlQuery remaining(database);
  if (!remaining.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM scan_discovery_journal_candidates "
        "WHERE session_id=? AND generation=? AND state=0)")))
  {
    return failLease(remaining.lastError().text());
  }
  remaining.bindValue(0, sessionId);
  remaining.bindValue(1, expectedIdentity.generation);
  if (!remaining.exec() || !remaining.next())
  {
    return failLease(remaining.lastError().text());
  }
  JournalCandidateLeaseResult result;
  result.candidates = std::move(candidates);
  result.morePending = remaining.value(0).toBool();
  if (!database.commit())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  return result;
}

bool DurableScanState::finishJournalCandidates(
  QSqlDatabase& database,
  const qint64 sessionId,
  const DiscoveryCandidatePlanIdentity& expectedIdentity,
  const qint64 currentLeaseRunId,
  const QByteArray& currentLeaseToken,
  const QVector<qint64>& acceptedIds,
  const QVector<qint64>& rejectedIds,
  const QString& rejectionReason,
  JournalCandidateFinishResult* result,
  QString* errorMessage,
  const bool manageTransaction,
  CandidateMembershipCheckDelta* membershipCheck)
{
  if (result != nullptr)
  {
    *result = {};
  }
  if (membershipCheck != nullptr)
  {
    *membershipCheck = {};
  }
  if (currentLeaseRunId <= 0 || currentLeaseToken.isEmpty()
      || acceptedIds.size() + rejectedIds.size() > kMaximumJournalPageRecords)
  {
    return fail(QStringLiteral("The journal candidate finish request is invalid."), errorMessage);
  }
  if (!rejectedIds.isEmpty()
      && (rejectionReason.trimmed().isEmpty() || rejectionReason.size() > 512))
  {
    return fail(QStringLiteral("The journal candidate rejection reason is invalid."), errorMessage);
  }
  QSet<qint64> uniqueIds;
  for (const qint64 id : acceptedIds)
  {
    if (id <= 0 || uniqueIds.contains(id))
    {
      return fail(QStringLiteral("The journal candidate finish ID list is invalid."), errorMessage);
    }
    uniqueIds.insert(id);
  }
  for (const qint64 id : rejectedIds)
  {
    if (id <= 0 || uniqueIds.contains(id))
    {
      return fail(QStringLiteral("The journal candidate finish ID list is invalid."), errorMessage);
    }
    uniqueIds.insert(id);
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const auto failFinish = [&](const QString& message) {
    if (result != nullptr)
    {
      *result = {};
    }
    if (membershipCheck != nullptr)
    {
      *membershipCheck = {};
    }
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(message, errorMessage);
  };
  if (!verifyJournalCandidatePlanIdentity(database, sessionId, expectedIdentity, errorMessage))
  {
    if (manageTransaction)
    {
      database.rollback();
    }
    return false;
  }
  QSqlQuery verify(database);
  if (!verify.prepare(QStringLiteral(
        "SELECT state,lease_run_id,lease_token FROM scan_discovery_journal_candidates "
        "WHERE id=? AND session_id=? AND generation=?")))
  {
    return failFinish(verify.lastError().text());
  }
  for (const qint64 id : std::as_const(uniqueIds))
  {
    verify.bindValue(0, id);
    verify.bindValue(1, sessionId);
    verify.bindValue(2, expectedIdentity.generation);
    if (!verify.exec() || !verify.next())
    {
      return failFinish(QStringLiteral("A journal candidate lease row was not found."));
    }
    if (verify.value(0).toInt() != static_cast<int>(JournalCandidateState::Leased)
        || verify.value(1).toLongLong() != currentLeaseRunId
        || verify.value(2).toByteArray() != currentLeaseToken)
    {
      return failFinish(QStringLiteral("A journal candidate lease owner changed."));
    }
    verify.finish();
  }
  QSqlQuery update(database);
  if (!update.prepare(QStringLiteral(
        "UPDATE scan_discovery_journal_candidates SET state=?,lease_run_id=0,"
        "lease_token=NULL,error=?,updated_ms=? WHERE id=? AND session_id=? AND generation=? "
        "AND state=1 AND lease_run_id=? AND lease_token=?")))
  {
    return failFinish(update.lastError().text());
  }
  const qint64 timestamp = nowMs();
  const auto finishIds = [&](const QVector<qint64>& ids, const JournalCandidateState state,
                             const QString& error) {
    for (const qint64 id : ids)
    {
      update.bindValue(0, static_cast<int>(state));
      update.bindValue(1, error.isEmpty() ? QStringLiteral("") : error);
      update.bindValue(2, timestamp);
      update.bindValue(3, id);
      update.bindValue(4, sessionId);
      update.bindValue(5, expectedIdentity.generation);
      update.bindValue(6, currentLeaseRunId);
      update.bindValue(7, currentLeaseToken);
      if (!update.exec() || update.numRowsAffected() != 1)
      {
        return false;
      }
    }
    return true;
  };
  if (!finishIds(acceptedIds, JournalCandidateState::Accepted, QString())
      || !finishIds(rejectedIds, JournalCandidateState::Rejected, rejectionReason.left(512)))
  {
    return failFinish(
      update.lastError().text().isEmpty() ? QStringLiteral("The journal candidate lease could not be settled.")
                                          : update.lastError().text());
  }

  // Accepted and rejected journal candidates both reached a secure terminal
  // validation boundary.  Resolve their current-generation membership keys
  // from this bounded ID page before marking them; do not infer membership
  // from the journal queue or scan the whole candidate ledger.
  CandidateMembershipCheckDelta localMembershipCheck;
  const bool collectMembership = !uniqueIds.isEmpty();
  if (collectMembership)
  {
    QStringList placeholders;
    placeholders.reserve(uniqueIds.size());
    for (qsizetype index = 0; index < uniqueIds.size(); ++index)
    {
      placeholders.push_back(QStringLiteral("?"));
    }
    QSqlQuery paths(database);
    if (!paths.prepare(QStringLiteral(
          "SELECT DISTINCT candidate.path_key "
          "FROM scan_discovery_journal_candidates AS candidate "
          "WHERE candidate.session_id=? AND candidate.generation=? "
          "AND candidate.state IN (2,3) AND candidate.id IN (%1)")
            .arg(placeholders.join(QLatin1Char(',')))))
    {
      return failFinish(paths.lastError().text());
    }
    int bindIndex = 0;
    paths.bindValue(bindIndex++, sessionId);
    paths.bindValue(bindIndex++, expectedIdentity.generation);
    for (const qint64 id : uniqueIds)
    {
      paths.bindValue(bindIndex++, id);
    }
    if (!paths.exec())
    {
      return failFinish(paths.lastError().text());
    }
    QSet<QByteArray> candidateKeys;
    while (paths.next())
    {
      candidateKeys.insert(paths.value(0).toByteArray());
    }
    if (paths.lastError().isValid())
    {
      return failFinish(paths.lastError().text());
    }
    QSet<QByteArray> ownedKeys;
    for (const QByteArray& candidateKey : std::as_const(candidateKeys))
    {
      QString lookupError;
      const std::optional<int> memberGeneration =
        DurableScanState::lookupCandidateMembershipPlanGeneration(
          database, sessionId, candidateKey, &lookupError);
      if (!memberGeneration.has_value())
      {
        return failFinish(
          lookupError.isEmpty() ? QStringLiteral("Journal membership lookup failed.") : lookupError);
      }
      if (*memberGeneration == expectedIdentity.generation)
      {
        ownedKeys.insert(candidateKey);
      }
    }
    if (candidateKeys.isEmpty() || candidateKeys != ownedKeys)
    {
      return failFinish(
        QStringLiteral("A terminal journal candidate is missing current membership."));
    }
    QVector<QByteArray> pathKeys = ownedKeys.values().toVector();
    if (!DurableScanState::markCandidateMembershipsCheckedInTransaction(
          database,
          sessionId,
          expectedIdentity,
          pathKeys,
          &localMembershipCheck.newlyChecked,
          errorMessage,
          false))
    {
      return failFinish(
        errorMessage != nullptr && !errorMessage->isEmpty()
          ? *errorMessage
          : QStringLiteral("The journal membership could not be marked."));
    }
    if (!readUniqueCheckedReceipt(
          database,
          sessionId,
          expectedIdentity.generation,
          &localMembershipCheck,
          errorMessage))
    {
      return failFinish(
        errorMessage != nullptr && !errorMessage->isEmpty()
          ? *errorMessage
          : QStringLiteral("The journal membership receipt could not be read."));
    }
  }
  // The normal caller invokes this method inside the page-publication
  // transaction (manageTransaction=false).  Only that atomic boundary may
  // clear the marker; a standalone finish leaves it for explicit publication
  // or cancellation cleanup.
  bool leaseRowsRemain = false;
  bool stageRowsRemain = false;
  if (!manageTransaction)
  {
    QSqlQuery remainingLease(database);
    if (!remainingLease.prepare(QStringLiteral(
          "SELECT EXISTS(SELECT 1 FROM scan_discovery_journal_candidates "
          "WHERE session_id=? AND generation=? AND state=1 "
          "AND lease_run_id=? AND lease_token=?)")))
    {
      return failFinish(remainingLease.lastError().text());
    }
    remainingLease.bindValue(0, sessionId);
    remainingLease.bindValue(1, expectedIdentity.generation);
    remainingLease.bindValue(2, currentLeaseRunId);
    remainingLease.bindValue(3, currentLeaseToken);
    if (!remainingLease.exec() || !remainingLease.next())
    {
      return failFinish(remainingLease.lastError().text());
    }
    leaseRowsRemain = remainingLease.value(0).toBool();

    QSqlQuery remainingStage(database);
    if (!remainingStage.prepare(QStringLiteral(
          "SELECT EXISTS(SELECT 1 FROM scan_stage_files WHERE last_seen_run=?)")))
    {
      return failFinish(remainingStage.lastError().text());
    }
    remainingStage.bindValue(0, currentLeaseRunId);
    if (!remainingStage.exec() || !remainingStage.next())
    {
      return failFinish(remainingStage.lastError().text());
    }
    stageRowsRemain = remainingStage.value(0).toBool();
  }
  if (!manageTransaction && !leaseRowsRemain && !stageRowsRemain
      && !clearJournalStageRunMarker(
        database,
        currentLeaseRunId,
        sessionId,
        expectedIdentity.generation,
        currentLeaseRunId,
        currentLeaseToken,
        errorMessage,
        false))
  {
    return failFinish(
      errorMessage != nullptr && !errorMessage->isEmpty()
        ? *errorMessage
        : QStringLiteral("The journal stage-run marker could not be cleared."));
  }
  if (manageTransaction && !database.commit())
  {
    const QString commitError = database.lastError().text();
    if (result != nullptr)
    {
      *result = {};
    }
    if (membershipCheck != nullptr)
    {
      *membershipCheck = {};
    }
    return rollback(database, commitError, errorMessage);
  }
  if (membershipCheck != nullptr)
  {
    // With manageTransaction=false the surrounding page-publication
    // transaction owns durability; this is a provisional receipt until that
    // caller commits.  A standalone finish publishes only after our commit.
    *membershipCheck = localMembershipCheck;
  }
  if (result != nullptr)
  {
    result->acceptedCount = acceptedIds.size();
    result->rejectedCount = rejectedIds.size();
    result->membershipCheck = localMembershipCheck;
  }
  return true;
}

std::optional<JournalCandidateReturnResult> DurableScanState::returnJournalCandidates(
  QSqlDatabase& database,
  const qint64 sessionId,
  const int generation,
  const qint64 leaseRunId,
  const QByteArray& leaseToken,
  const QVector<qint64>& candidateIds,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (sessionId <= 0 || generation <= 0 || leaseRunId <= 0 || leaseToken.isEmpty()
      || candidateIds.size() > kMaximumJournalPageRecords)
  {
    fail(QStringLiteral("The journal candidate return request is invalid."), errorMessage);
    return std::nullopt;
  }
  QSet<qint64> uniqueIds;
  for (const qint64 id : candidateIds)
  {
    if (id <= 0 || uniqueIds.contains(id))
    {
      fail(QStringLiteral("The journal candidate return ID list is invalid."), errorMessage);
      return std::nullopt;
    }
    uniqueIds.insert(id);
  }
  if (manageTransaction && !database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto failReturn = [&](const QString& message)
    -> std::optional<JournalCandidateReturnResult> {
    if (manageTransaction)
    {
      database.rollback();
    }
    fail(message, errorMessage);
    return std::nullopt;
  };
  QVector<qint64> ids = candidateIds;
  QSqlQuery select(database);
  if (ids.isEmpty())
  {
    if (!select.prepare(QStringLiteral(
          "SELECT id FROM scan_discovery_journal_candidates "
          "WHERE session_id=? AND generation=? AND state=1 AND lease_run_id=? "
          "AND lease_token=? ORDER BY source_usn,id LIMIT ?")))
    {
      return failReturn(select.lastError().text());
    }
    select.bindValue(0, sessionId);
    select.bindValue(1, generation);
    select.bindValue(2, leaseRunId);
    select.bindValue(3, leaseToken);
    select.bindValue(4, kMaximumJournalPageRecords);
    if (!select.exec())
    {
      return failReturn(select.lastError().text());
    }
    while (select.next())
    {
      ids.push_back(select.value(0).toLongLong());
    }
    if (select.lastError().isValid())
    {
      return failReturn(select.lastError().text());
    }
  }
  QSqlQuery verify(database);
  if (!verify.prepare(QStringLiteral(
        "SELECT state,lease_run_id,lease_token FROM scan_discovery_journal_candidates "
        "WHERE id=? AND session_id=? AND generation=?")))
  {
    return failReturn(verify.lastError().text());
  }
  QVector<qint64> owned;
  owned.reserve(ids.size());
  for (const qint64 id : std::as_const(ids))
  {
    verify.bindValue(0, id);
    verify.bindValue(1, sessionId);
    verify.bindValue(2, generation);
    if (!verify.exec() || !verify.next())
    {
      return failReturn(QStringLiteral("A journal candidate return row was not found."));
    }
    const int state = verify.value(0).toInt();
    if (state == static_cast<int>(JournalCandidateState::Leased))
    {
      if (verify.value(1).toLongLong() != leaseRunId
          || verify.value(2).toByteArray() != leaseToken)
      {
        return failReturn(QStringLiteral("A journal candidate return owner changed."));
      }
      owned.push_back(id);
    }
    else if (state != static_cast<int>(JournalCandidateState::Pending)
             && state != static_cast<int>(JournalCandidateState::Accepted)
             && state != static_cast<int>(JournalCandidateState::Rejected))
    {
      return failReturn(QStringLiteral("A journal candidate row has an invalid state."));
    }
    verify.finish();
  }
  QSqlQuery update(database);
  if (!update.prepare(QStringLiteral(
        "UPDATE scan_discovery_journal_candidates SET state=0,lease_run_id=0,"
        "lease_token=NULL,updated_ms=? WHERE id=? AND session_id=? AND generation=? "
        "AND state=1 AND lease_run_id=? AND lease_token=?")))
  {
    return failReturn(update.lastError().text());
  }
  const qint64 timestamp = nowMs();
  for (const qint64 id : std::as_const(owned))
  {
    update.bindValue(0, timestamp);
    update.bindValue(1, id);
    update.bindValue(2, sessionId);
    update.bindValue(3, generation);
    update.bindValue(4, leaseRunId);
    update.bindValue(5, leaseToken);
    if (!update.exec() || update.numRowsAffected() != 1)
    {
      return failReturn(
        update.lastError().text().isEmpty() ? QStringLiteral("The journal candidate could not be returned.")
                                            : update.lastError().text());
    }
  }
  QSqlQuery remaining(database);
  if (!remaining.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM scan_discovery_journal_candidates "
        "WHERE session_id=? AND generation=? AND state=1 AND lease_run_id=? AND lease_token=?)")))
  {
    return failReturn(remaining.lastError().text());
  }
  remaining.bindValue(0, sessionId);
  remaining.bindValue(1, generation);
  remaining.bindValue(2, leaseRunId);
  remaining.bindValue(3, leaseToken);
  if (!remaining.exec() || !remaining.next())
  {
    return failReturn(remaining.lastError().text());
  }
  JournalCandidateReturnResult result;
  result.returnedCount = owned.size();
  result.moreLeased = remaining.value(0).toBool();
  if (manageTransaction && !database.commit())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  return result;
}

bool DurableScanState::markJournalStageRun(
  QSqlDatabase& database,
  const qint64 scanRunId,
  const qint64 sessionId,
  const int generation,
  const qint64 leaseRunId,
  const QByteArray& leaseToken,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  if (!markJournalStageRunInTransaction(
        database,
        scanRunId,
        sessionId,
        generation,
        leaseRunId,
        leaseToken,
        errorMessage))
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
  return true;
}

std::optional<JournalStageRunMarker> DurableScanState::loadJournalStageRunMarker(
  const QSqlDatabase& database,
  const qint64 scanRunId,
  QString* errorMessage)
{
  if (scanRunId <= 0)
  {
    fail(QStringLiteral("The journal stage-run identifier is invalid."), errorMessage);
    return std::nullopt;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT scan_run_id,session_id,generation,lease_run_id,lease_token "
        "FROM scan_journal_stage_run_markers WHERE scan_run_id=?")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, scanRunId);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  if (!query.next())
  {
    if (query.lastError().isValid())
    {
      fail(query, errorMessage);
    }
    return std::nullopt;
  }
  JournalStageRunMarker marker;
  marker.scanRunId = query.value(0).toLongLong();
  marker.sessionId = query.value(1).toLongLong();
  marker.generation = query.value(2).toInt();
  marker.leaseRunId = query.value(3).toLongLong();
  marker.leaseToken = query.value(4).toByteArray();
  if (marker.scanRunId <= 0 || marker.sessionId <= 0 || marker.generation <= 0
      || marker.leaseRunId <= 0 || marker.leaseToken.isEmpty())
  {
    fail(QStringLiteral("The persisted journal stage-run marker is malformed."), errorMessage);
    return std::nullopt;
  }
  return marker;
}

bool DurableScanState::clearJournalStageRunMarker(
  QSqlDatabase& database,
  const qint64 scanRunId,
  const qint64 sessionId,
  const int generation,
  const qint64 leaseRunId,
  const QByteArray& leaseToken,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (scanRunId <= 0 || sessionId <= 0 || generation <= 0 || leaseRunId <= 0
      || leaseToken.isEmpty())
  {
    return fail(QStringLiteral("The journal stage-run marker identity is invalid."), errorMessage);
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const auto failClear = [&](const QString& message) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(message, errorMessage);
  };
  QSqlQuery clear(database);
  if (!clear.prepare(QStringLiteral(
        "DELETE FROM scan_journal_stage_run_markers WHERE scan_run_id=? "
        "AND session_id=? AND generation=? AND lease_run_id=? AND lease_token=?")))
  {
    return failClear(clear.lastError().text());
  }
  clear.bindValue(0, scanRunId);
  clear.bindValue(1, sessionId);
  clear.bindValue(2, generation);
  clear.bindValue(3, leaseRunId);
  clear.bindValue(4, leaseToken);
  if (!clear.exec())
  {
    return failClear(clear.lastError().text());
  }
  if (clear.numRowsAffected() == 0)
  {
    QSqlQuery existing(database);
    if (!existing.prepare(QStringLiteral(
          "SELECT session_id,generation,lease_run_id,lease_token "
          "FROM scan_journal_stage_run_markers WHERE scan_run_id=?")))
    {
      return failClear(existing.lastError().text());
    }
    existing.bindValue(0, scanRunId);
    if (!existing.exec())
    {
      return failClear(existing.lastError().text());
    }
    if (existing.next())
    {
      return failClear(QStringLiteral("The journal stage-run marker owner changed."));
    }
    if (existing.lastError().isValid())
    {
      return failClear(existing.lastError().text());
    }
    // Repeated cancellation after an earlier successful clear is idempotent.
  }
  if (manageTransaction && !database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::markPreparedStageRun(
  QSqlDatabase& database,
  const qint64 scanRunId,
  const qint64 sessionId,
  const int generation,
  const qint64 leaseRunId,
  const QByteArray& leaseToken,
  const QVector<qint64>& leasedFileIds,
  QString* errorMessage,
  const bool manageTransaction)
{
  const PreparedStageRunMarkerOwner owner{
    .scanRunId = scanRunId,
    .sessionId = sessionId,
    .generation = generation,
    .leaseRunId = leaseRunId,
    .leaseToken = leaseToken,
  };
  if (!validatePreparedStageRunOwner(owner, sessionId, errorMessage)
      || leasedFileIds.isEmpty())
  {
    if (errorMessage != nullptr && errorMessage->isEmpty())
    {
      *errorMessage = QStringLiteral(
        "A Prepared stage-run marker requires an exact non-empty lease.");
    }
    return false;
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  if (!markPreparedStageRunInTransaction(
        database, owner, leasedFileIds, owner.sessionId, errorMessage))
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
  return true;
}

std::optional<PreparedStageRunMarker> DurableScanState::loadPreparedStageRunMarker(
  const QSqlDatabase& database,
  const qint64 scanRunId,
  QString* errorMessage)
{
  if (scanRunId <= 0)
  {
    fail(QStringLiteral("The Prepared stage-run identifier is invalid."), errorMessage);
    return std::nullopt;
  }
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT scan_run_id,session_id,generation,lease_run_id,lease_token,"
        "leased_file_ids,created_ms,updated_ms "
        "FROM scan_prepared_stage_run_markers WHERE scan_run_id=?")))
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, scanRunId);
  if (!query.exec())
  {
    fail(query, errorMessage);
    return std::nullopt;
  }
  if (!query.next())
  {
    if (query.lastError().isValid())
    {
      fail(query, errorMessage);
    }
    return std::nullopt;
  }
  PreparedStageRunMarker marker;
  marker.scanRunId = query.value(0).toLongLong();
  marker.sessionId = query.value(1).toLongLong();
  marker.generation = query.value(2).toInt();
  marker.leaseRunId = query.value(3).toLongLong();
  marker.leaseToken = query.value(4).toByteArray();
  const auto fileIds = decodePreparedStageRunFileIds(query.value(5).toByteArray(), errorMessage);
  if (!fileIds.has_value())
  {
    return std::nullopt;
  }
  marker.leasedFileIds = *fileIds;
  const qint64 createdMs = query.value(6).toLongLong();
  const qint64 updatedMs = query.value(7).toLongLong();
  if (marker.scanRunId != scanRunId || marker.sessionId <= 0 || marker.generation <= 0
      || marker.leaseRunId <= 0 || marker.leaseToken.isEmpty() || createdMs < 0
      || updatedMs < createdMs)
  {
    fail(QStringLiteral("The persisted Prepared stage-run marker is malformed."), errorMessage);
    return std::nullopt;
  }
  return marker;
}

bool DurableScanState::clearPreparedStageRunMarker(
  QSqlDatabase& database,
  const qint64 scanRunId,
  const qint64 sessionId,
  const int generation,
  const qint64 leaseRunId,
  const QByteArray& leaseToken,
  QString* errorMessage,
  const bool manageTransaction)
{
  const PreparedStageRunMarkerOwner owner{
    .scanRunId = scanRunId,
    .sessionId = sessionId,
    .generation = generation,
    .leaseRunId = leaseRunId,
    .leaseToken = leaseToken,
  };
  if (!validatePreparedStageRunOwner(owner, sessionId, errorMessage))
  {
    return false;
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const auto failClear = [&](const QString& message) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(message, errorMessage);
  };

  QSqlQuery existing(database);
  if (!existing.prepare(QStringLiteral(
        "SELECT session_id,generation,lease_run_id,lease_token,leased_file_ids "
        "FROM scan_prepared_stage_run_markers WHERE scan_run_id=?")))
  {
    return failClear(existing.lastError().text());
  }
  existing.bindValue(0, scanRunId);
  if (!existing.exec())
  {
    return failClear(existing.lastError().text());
  }
  if (!existing.next())
  {
    if (existing.lastError().isValid())
    {
      return failClear(existing.lastError().text());
    }
    if (manageTransaction && !database.commit())
    {
      return rollback(database, database.lastError().text(), errorMessage);
    }
    return true;
  }
  if (existing.value(0).toLongLong() != owner.sessionId
      || existing.value(1).toInt() != owner.generation
      || existing.value(2).toLongLong() != owner.leaseRunId
      || existing.value(3).toByteArray() != owner.leaseToken)
  {
    return failClear(QStringLiteral("The Prepared stage-run marker owner changed."));
  }
  const auto fileIds = decodePreparedStageRunFileIds(existing.value(4).toByteArray(), errorMessage);
  if (!fileIds.has_value())
  {
    if (manageTransaction)
    {
      database.rollback();
    }
    return false;
  }

  QSqlQuery stageRows(database);
  if (!stageRows.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM scan_stage_files WHERE last_seen_run=?)")))
  {
    return failClear(stageRows.lastError().text());
  }
  stageRows.bindValue(0, scanRunId);
  if (!stageRows.exec() || !stageRows.next())
  {
    return failClear(stageRows.lastError().text());
  }
  if (stageRows.value(0).toBool())
  {
    return failClear(QStringLiteral("The Prepared stage-run still has staged rows."));
  }
  if (!verifyPreparedStageRunHasNoLeasedIds(database, owner.sessionId, *fileIds, errorMessage))
  {
    if (manageTransaction)
    {
      database.rollback();
    }
    return false;
  }

  QSqlQuery clear(database);
  if (!clear.prepare(QStringLiteral(
        "DELETE FROM scan_prepared_stage_run_markers WHERE scan_run_id=? "
        "AND session_id=? AND generation=? AND lease_run_id=? AND lease_token=?")))
  {
    return failClear(clear.lastError().text());
  }
  clear.bindValue(0, owner.scanRunId);
  clear.bindValue(1, owner.sessionId);
  clear.bindValue(2, owner.generation);
  clear.bindValue(3, owner.leaseRunId);
  clear.bindValue(4, owner.leaseToken);
  if (!clear.exec())
  {
    return failClear(clear.lastError().text());
  }
  if (clear.numRowsAffected() != 1)
  {
    return failClear(QStringLiteral("The Prepared stage-run marker owner changed."));
  }
  if (manageTransaction && !database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

bool DurableScanState::commitJournalPage(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& volumeKey,
  const QVector<qint64>& appliedQueueIds,
  const QVector<qint64>& rejectedQueueIds,
  const qint64 cursorUsn,
  QString* errorMessage,
  const bool manageTransaction)
{
  if (
    appliedQueueIds.size() + rejectedQueueIds.size() > kMaximumJournalPageRecords || cursorUsn < 0
    || volumeKey.isEmpty())
  {
    return fail(QStringLiteral("The journal commit page is invalid."), errorMessage);
  }
  if (manageTransaction && !database.transaction())
  {
    return fail(database.lastError().text(), errorMessage);
  }
  const auto failPage = [&](const QString& message) {
    if (manageTransaction)
    {
      database.rollback();
    }
    return fail(message, errorMessage);
  };
  const auto failPageQuery = [&](const QSqlQuery& query) {
    return failPage(query.lastError().text());
  };
  const auto updateIds = [&](const QVector<qint64>& ids, const int state) {
    if (ids.isEmpty())
    {
      return true;
    }
    QSet<qint64> uniqueIds(ids.begin(), ids.end());
    if (uniqueIds.size() != ids.size())
    {
      return fail(
        QStringLiteral("A journal page contains duplicate queue identifiers."), errorMessage);
    }
    QStringList placeholders(ids.size(), QStringLiteral("?"));
    QSqlQuery query(database);
    query.prepare(
      QStringLiteral(
        "UPDATE scan_change_queue SET state = ? WHERE session_id = ? AND volume_key = ? "
        "AND state = 0 AND usn < ? AND id IN (%1)")
        .arg(placeholders.join(QLatin1Char(','))));
    int index = 0;
    query.bindValue(index++, state);
    query.bindValue(index++, sessionId);
    query.bindValue(index++, volumeKey);
    query.bindValue(index++, cursorUsn);
    for (const qint64 id : ids)
    {
      query.bindValue(index++, id);
    }
    if (!query.exec())
    {
      return fail(query, errorMessage);
    }
    if (query.numRowsAffected() != ids.size())
    {
      return fail(
        QStringLiteral("A journal queue item was stale or outside the fenced volume."),
        errorMessage);
    }
    return true;
  };
  if (!updateIds(appliedQueueIds, 1) || !updateIds(rejectedQueueIds, 2))
  {
    if (manageTransaction)
    {
      database.rollback();
    }
    return false;
  }
  QSqlQuery unapplied(database);
  unapplied.prepare(QStringLiteral(
    "SELECT EXISTS(SELECT 1 FROM scan_change_queue INDEXED BY idx_scan_change_queue_pending "
    "WHERE session_id = ? AND volume_key = ? AND state = 0 AND usn < ?)"));
  unapplied.bindValue(0, sessionId);
  unapplied.bindValue(1, volumeKey);
  unapplied.bindValue(2, cursorUsn);
  if (!unapplied.exec() || !unapplied.next())
  {
    return failPageQuery(unapplied);
  }
  if (unapplied.value(0).toBool())
  {
    return failPage(QStringLiteral("The journal checkpoint cannot pass an unapplied change."));
  }
  QSqlQuery checkpoint(database);
  checkpoint.prepare(QStringLiteral(
    "UPDATE scan_discovery_volumes SET cursor_usn = ? "
    "WHERE session_id = ? AND volume_key = ? AND cursor_usn <= ? AND fence_usn >= ?"));
  checkpoint.bindValue(0, cursorUsn);
  checkpoint.bindValue(1, sessionId);
  checkpoint.bindValue(2, volumeKey);
  checkpoint.bindValue(3, cursorUsn);
  checkpoint.bindValue(4, cursorUsn);
  if (!checkpoint.exec() || checkpoint.numRowsAffected() != 1)
  {
    return failPage(
      checkpoint.lastError().text().isEmpty()
        ? QStringLiteral("The journal checkpoint fence rejected the page.")
        : checkpoint.lastError().text());
  }
  if (manageTransaction && !database.commit())
  {
    return rollback(database, database.lastError().text(), errorMessage);
  }
  return true;
}

std::optional<JournalQueuePruneResult> DurableScanState::pruneJournalQueue(
  QSqlDatabase& database,
  const qint64 sessionId,
  const QByteArray& volumeKey,
  const qint64 cursorUsn,
  const int maximumRows,
  QString* errorMessage)
{
  if (sessionId <= 0 || volumeKey.isEmpty() || cursorUsn < 0 || maximumRows <= 0)
  {
    fail(QStringLiteral("The journal queue prune request is invalid."), errorMessage);
    return std::nullopt;
  }
  if (!database.transaction())
  {
    fail(database.lastError().text(), errorMessage);
    return std::nullopt;
  }
  const auto rollbackWith = [&](const QString& message)
    -> std::optional<JournalQueuePruneResult> {
    database.rollback();
    fail(message, errorMessage);
    return std::nullopt;
  };

  // Keep the delete bounded and keyed by the same ordering used by the
  // pending-queue index. Only terminal rows at or before the already
  // committed cursor qualify; a pending tombstone can never be removed by
  // maintenance and therefore continues to fence the next checkpoint.
  QSqlQuery prune(database);
  if (!prune.prepare(QStringLiteral(
        "DELETE FROM scan_change_queue WHERE id IN ("
        "SELECT id FROM scan_change_queue "
        "WHERE session_id = ? AND volume_key = ? AND state IN (1,2) AND usn <= ? "
        "ORDER BY usn, id LIMIT ?)")))
  {
    return rollbackWith(prune.lastError().text());
  }
  prune.bindValue(0, sessionId);
  prune.bindValue(1, volumeKey);
  prune.bindValue(2, cursorUsn);
  prune.bindValue(3, maximumRows);
  if (!prune.exec())
  {
    return rollbackWith(prune.lastError().text());
  }
  const qint64 removed = qMax<qint64>(0, prune.numRowsAffected());

  QSqlQuery remaining(database);
  if (!remaining.prepare(QStringLiteral(
        "SELECT EXISTS(SELECT 1 FROM scan_change_queue "
        "WHERE session_id = ? AND volume_key = ? AND state IN (1,2) AND usn <= ?)")))
  {
    return rollbackWith(remaining.lastError().text());
  }
  remaining.bindValue(0, sessionId);
  remaining.bindValue(1, volumeKey);
  remaining.bindValue(2, cursorUsn);
  if (!remaining.exec() || !remaining.next())
  {
    return rollbackWith(remaining.lastError().text());
  }

  JournalQueuePruneResult result{
    .rowsPruned = removed,
    .moreRemaining = remaining.value(0).toBool(),
  };
  if (!database.commit())
  {
    return rollbackWith(database.lastError().text());
  }
  return result;
}

}  // namespace dedup
