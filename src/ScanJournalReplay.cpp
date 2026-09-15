#include "ScanJournalReplay.h"

#include "DatabaseManager.h"
#include "Diagnostics.h"
#include "FileIdentity.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "JournalCursorPolicy.h"
#include "PathUtils.h"
#include "WindowsLocator.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QHash>
#include <QtCore/QMutexLocker>
#include <QtCore/QSet>
#include <QtCore/QUuid>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <array>
#include <filesystem>
#include <ranges>
#include <utility>

namespace scan_internal {

namespace {

constexpr std::array<QLatin1StringView, 11> kPhotoExtensions = {
  QLatin1StringView("jpg"),
  QLatin1StringView("jpeg"),
  QLatin1StringView("png"),
  QLatin1StringView("bmp"),
  QLatin1StringView("gif"),
  QLatin1StringView("tif"),
  QLatin1StringView("tiff"),
  QLatin1StringView("webp"),
  QLatin1StringView("heic"),
  QLatin1StringView("heif"),
  QLatin1StringView("avif"),
};

constexpr std::array<QLatin1StringView, 11> kVideoExtensions = {
  QLatin1StringView("mp4"),
  QLatin1StringView("mov"),
  QLatin1StringView("mkv"),
  QLatin1StringView("avi"),
  QLatin1StringView("wmv"),
  QLatin1StringView("flv"),
  QLatin1StringView("webm"),
  QLatin1StringView("m4v"),
  QLatin1StringView("ts"),
  QLatin1StringView("mpeg"),
  QLatin1StringView("mpg"),
};

template<std::size_t Size>
bool containsExtension(const std::array<QLatin1StringView, Size>& extensions, QStringView value)
{
  return std::ranges::any_of(extensions, [&value](QLatin1StringView extension) {
    return value.compare(extension, Qt::CaseInsensitive) == 0;
  });
}

QString casePreservingScopePrefix(const QString& scopePath)
{
  const auto locator = dedup::parseWindowsAbsoluteLocator(QStringView(scopePath));
  if (!locator)
  {
    return {};
  }
  QString prefix = locator->lexical();
  if (!prefix.endsWith(QLatin1Char('/')))
  {
    prefix += QLatin1Char('/');
  }
  return prefix;
}

}  // namespace

bool classifyMediaExtension(
  QStringView extension, dedup::MediaMode mode, dedup::MediaType* outMediaType)
{
  const bool isPhoto = containsExtension(kPhotoExtensions, extension);
  const bool isVideo = containsExtension(kVideoExtensions, extension);
  if (!isPhoto && !isVideo)
  {
    return false;
  }

  if (mode == dedup::MediaMode::Photos && !isPhoto)
  {
    return false;
  }
  if (mode == dedup::MediaMode::Videos && !isVideo)
  {
    return false;
  }

  if (outMediaType != nullptr)
  {
    *outMediaType = isPhoto ? dedup::MediaType::Photo : dedup::MediaType::Video;
  }
  return true;
}

QStringView extensionViewForPath(const QString& path)
{
  const qsizetype lastSlash = path.lastIndexOf(QLatin1Char('/'));
  const qsizetype lastBackslash = path.lastIndexOf(QLatin1Char('\\'));
  const qsizetype lastSeparator = qMax(lastSlash, lastBackslash);
  const qsizetype lastDot = path.lastIndexOf(QLatin1Char('.'));
  if (lastDot <= lastSeparator || lastDot + 1 >= path.size())
  {
    return {};
  }
  return QStringView(path).sliced(lastDot + 1);
}

bool classifyMediaPath(const QString& path, dedup::MediaMode mode, dedup::MediaType* outMediaType)
{
  return classifyMediaExtension(extensionViewForPath(path), mode, outMediaType);
}

QString normalizedScopePrefix(const QString& scopePath)
{
  return dedup::normalizeScopePrefixForCompare(scopePath);
}

QStringList collapseCoveredScopes(const QStringList& scopes)
{
  struct ScopeEntry
  {
    QString path;
    QString prefix;
  };

  QVector<ScopeEntry> collapsed;
  collapsed.reserve(scopes.size());

  for (const QString& scopePath : scopes)
  {
    const QString prefix = casePreservingScopePrefix(scopePath);
    if (prefix.isEmpty())
    {
      continue;
    }

    bool coveredByExistingScope = false;
    for (const ScopeEntry& existing : collapsed)
    {
      if (prefix.startsWith(existing.prefix))
      {
        coveredByExistingScope = true;
        break;
      }
    }
    if (coveredByExistingScope)
    {
      continue;
    }

    collapsed.erase(
      std::remove_if(
        collapsed.begin(),
        collapsed.end(),
        [&prefix](const ScopeEntry& existing) { return existing.prefix.startsWith(prefix); }),
      collapsed.end());
    collapsed.push_back(ScopeEntry{.path = scopePath, .prefix = prefix});
  }

  QStringList result;
  result.reserve(collapsed.size());
  for (const ScopeEntry& entry : collapsed)
  {
    result.push_back(entry.path);
  }
  return result;
}

bool lexicalPathUnderAnyScope(
  const QString& normalizedFilePath, const QStringList& normalizedScopePrefixes)
{
  // Scopes are pre-normalized with trailing '/', so simple startsWith is safe.
  return std::ranges::any_of(
    normalizedScopePrefixes, [&normalizedFilePath](const QString& scopePrefix) {
      return normalizedFilePath.startsWith(scopePrefix, Qt::CaseInsensitive);
    });
}

bool pathUnderAnyScope(const QString& filePath, const QStringList& normalizedScopePrefixes)
{
  // Early return for empty scope list.
  if (normalizedScopePrefixes.isEmpty())
  {
    return false;
  }

  const auto locator = dedup::parseWindowsAbsoluteLocator(QStringView(filePath));
  if (!locator)
  {
    return false;
  }
  return lexicalPathUnderAnyScope(locator->lexical(), normalizedScopePrefixes);
}

// Same comparison as directoryUnderAnyScope for a path that was already
// parsed: its lexical form is lowered and slash-terminated exactly like
// normalizeScopePrefixForCompare would do after re-parsing it.
bool lexicalDirectoryUnderAnyScope(
  const QString& normalizedDirectoryPath, const QStringList& normalizedScopePrefixes)
{
  if (normalizedScopePrefixes.isEmpty() || normalizedDirectoryPath.isEmpty())
  {
    return false;
  }
#ifdef Q_OS_WIN
  QString normalizedDirectoryPrefix = normalizedDirectoryPath.toLower();
#else
  QString normalizedDirectoryPrefix = normalizedDirectoryPath;
#endif
  if (!normalizedDirectoryPrefix.endsWith(QLatin1Char('/')))
  {
    normalizedDirectoryPrefix += QLatin1Char('/');
  }
  return std::ranges::any_of(
    normalizedScopePrefixes, [&normalizedDirectoryPrefix](const QString& scopePrefix) {
      return normalizedDirectoryPrefix.startsWith(scopePrefix, Qt::CaseInsensitive);
    });
}

bool directoryUnderAnyScope(
  const QString& directoryPath, const QStringList& normalizedScopePrefixes)
{
  if (normalizedScopePrefixes.isEmpty())
  {
    return false;
  }

  const QString normalizedDirectoryPrefix = normalizedScopePrefix(directoryPath);
  if (normalizedDirectoryPrefix.isEmpty())
  {
    return false;
  }

  return std::ranges::any_of(
    normalizedScopePrefixes, [&normalizedDirectoryPrefix](const QString& scopePrefix) {
      return normalizedDirectoryPrefix.startsWith(scopePrefix, Qt::CaseInsensitive);
    });
}

[[nodiscard]] JournalPlanFenceCaptureResult captureJournalPlanFences(
  const std::shared_ptr<DbWriteCoordinator>& writer,
  const std::shared_ptr<dedup::WorkScheduler>& scheduler,
  const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
  const qint64 sessionId,
  const dedup::DiscoveryCandidatePlanIdentity& identity,
  const QVector<ScanJournalBaseline>& baselines,
  BoundedUsnOptions nativeOptions,
  const std::function<bool()>& cancelled)
{
  JournalPlanFenceCaptureResult outcome;
  struct Volume
  {
    QByteArray key;
    QByteArray serial;
    QByteArray journal;
    qint64 cursor = 0;
    qint64 fence = 0;
    int state = 0;
    std::optional<dedup::JournalMaterializationWitness> witness;
  };
  struct Snapshot
  {
    QVector<Volume> volumes;
    bool stale = false;
    QString error;
  };
  if (cancelled())
  {
    return outcome;
  }
  const Snapshot snapshot = writer->submitCancellable(
    [sessionId, identity](QSqlDatabase& database) {
      Snapshot value;
      QSqlQuery session(database);
      session.prepare(QStringLiteral(
        "SELECT generation,authorization_epoch,configuration_digest,state "
        "FROM scan_discovery_sessions WHERE id=?"));
      session.addBindValue(sessionId);
      if (!session.exec())
      {
        value.error = session.lastError().text();
        return value;
      }
      if (!session.next() || session.value(0).toInt() != identity.generation
          || session.value(1).toULongLong() != identity.authorizationEpoch
          || session.value(2).toByteArray() != identity.configurationDigest
          || session.value(3).toInt() == static_cast<int>(dedup::DiscoverySessionState::Failed))
      {
        value.stale = true;
        return value;
      }
      // A completed historical snapshot belongs to the next journal-only
      // successor. Do not attach new obligations to its immutable membership.
      if (session.value(3).toInt() == static_cast<int>(dedup::DiscoverySessionState::Complete))
      {
        return value;
      }
      session.finish();
      QSqlQuery volumes(database);
      volumes.prepare(QStringLiteral(
        "SELECT volume_key,volume_serial,journal_id,cursor_usn,fence_usn,state "
        "FROM scan_discovery_volumes WHERE session_id=? AND journal_supported=1"));
      volumes.addBindValue(sessionId);
      if (!volumes.exec())
      {
        value.error = volumes.lastError().text();
        return value;
      }
      while (volumes.next())
      {
        value.volumes.push_back(Volume{
          .key = volumes.value(0).toByteArray(),
          .serial = volumes.value(1).toByteArray(),
          .journal = volumes.value(2).toByteArray(),
          .cursor = volumes.value(3).toLongLong(),
          .fence = volumes.value(4).toLongLong(),
          .state = volumes.value(5).toInt(),
          .witness = std::nullopt,
        });
      }
      volumes.finish();
      for (Volume& volume : value.volumes)
      {
        volume.witness = dedup::DurableScanState::loadJournalMaterializationWitness(
          database, sessionId, volume.key, &value.error);
        if (!value.error.isEmpty())
        {
          break;
        }
      }
      return value;
    }, nativeOptions.stopToken,
    DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion).get();
  outcome.staleIdentity = snapshot.stale;
  outcome.error = snapshot.error;
  if (snapshot.stale || !snapshot.error.isEmpty() || cancelled())
  {
    return outcome;
  }
  for (const Volume& volume : snapshot.volumes)
  {
    if (cancelled())
    {
      return outcome;
    }
    if (volume.witness)
    {
      const auto& witness = *volume.witness;
      if (witness.generation != identity.generation
          || witness.authorizationEpoch != identity.authorizationEpoch
          || witness.configurationDigest != identity.configurationDigest
          || witness.volumeSerial != volume.serial || witness.journalId != volume.journal)
      {
        outcome.staleIdentity = true;
        return outcome;
      }
      continue;
    }
    const auto baseline = std::ranges::find(baselines, volume.key,
      &ScanJournalBaseline::durableVolumeKey);
    if (baseline == baselines.cend() || baseline->schedulerScopeIndex < 0)
    {
      // Native admission/volume recovery remains the foreground owner's job.
      // An absent root proof is never evidence that the journal is empty.
      return outcome;
    }
    auto native = executeScheduledUsn(scheduler, handleBudget,
      baseline->schedulerScopeIndex, nativeOptions,
      makeUsnQueryRequest(dedup::nativePath(baseline->representativeScope)));
    auto* queried = std::get_if<UsnQueryResult>(&native.value);
    if (cancelled() || !native.completed() || queried == nullptr || !*queried)
    {
      return outcome;
    }
    const auto& state = queried->value();
    if (dedup::volumeSerialBytes(state.volumeSerial) != volume.serial
        || dedup::volumeSerialBytes(state.journalId) != volume.journal
        || !dedup::UsnJournal::validateCheckpoint(state,
             dedup::UsnCheckpoint{state.journalId, volume.cursor}))
    {
      return outcome;
    }
    const qint64 endpoint = (volume.state == 2 || volume.state == 3)
      ? volume.fence : state.nextUsn;
    if (endpoint < volume.cursor || endpoint > state.nextUsn)
    {
      return outcome;
    }
    struct Reservation
    {
      std::optional<dedup::JournalMaterializationWitness> witness;
      bool stale = false;
      bool deferred = false;
      QString error;
    };
    const Reservation reservation = writer->submitCancellable(
      [sessionId, identity, volume, endpoint](QSqlDatabase& database) {
        Reservation receipt;
        const dedup::JournalMaterializationReservationFence expectedVolume{
          .state = volume.state,
          .cursorUsn = volume.cursor,
          .fenceUsn = volume.fence,
          .requireTraversalDrained = true,
        };
        receipt.witness = dedup::DurableScanState::reserveJournalMaterializationWitness(
          database, sessionId, volume.key, identity.generation,
          identity.authorizationEpoch, identity.configurationDigest,
          volume.serial, volume.journal, endpoint, &receipt.error,
          &expectedVolume, &receipt.deferred);
        if (!receipt.witness)
        {
          // Configuration can change while the native query is in flight.
          // Classify that receipt from authoritative fields, not localized
          // SQL/error text, so it follows the normal stale-ticket cancellation.
          QSqlQuery current(database);
          current.prepare(QStringLiteral(
            "SELECT generation,authorization_epoch,configuration_digest "
            "FROM scan_discovery_sessions WHERE id=?"));
          current.addBindValue(sessionId);
          if (current.exec())
          {
            receipt.stale = !current.next() || current.value(0).toInt() != identity.generation
              || current.value(1).toULongLong() != identity.authorizationEpoch
              || current.value(2).toByteArray() != identity.configurationDigest;
          }
        }
        return receipt;
      }, nativeOptions.stopToken,
      DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion).get();
    if (reservation.stale)
    {
      outcome.staleIdentity = true;
      return outcome;
    }
    if (reservation.deferred)
    {
      // A same-generation fallback restart is legitimate concurrent work,
      // not a scan failure. Its new traversal must drain before recapturing
      // J1; never resurrect the endpoint sampled before that restart.
      return outcome;
    }
    if (!reservation.witness || !reservation.error.isEmpty())
    {
      outcome.error = reservation.error.isEmpty()
        ? QStringLiteral("The discovery journal endpoint could not be reserved.")
        : reservation.error;
      return outcome;
    }
    qCInfo(dedup::diagnostics::scan).noquote()
      << QStringLiteral("candidate_plan_journal_fence session=%1 generation=%2 cursor=%3 fence=%4")
           .arg(sessionId).arg(identity.generation).arg(volume.cursor).arg(endpoint);
  }
  outcome.ready = !cancelled();
  return outcome;
}

[[nodiscard]] QByteArray journalContinuationToken(
  const QVector<ScanJournalBaseline>& baselines)
{
  QByteArray token;
  token.reserve(baselines.size() * 48);
  for (const ScanJournalBaseline& baseline : baselines)
  {
    token.append(baseline.durableVolumeKey.toHex());
    token.append(':');
    token.append(QByteArray::number(baseline.cursorUsn));
    token.append(':');
    token.append(QByteArray::number(baseline.fenceUsn));
    token.append(';');
  }
  return token;
}

[[nodiscard]] QString usnVolumeKey(const dedup::VolumeSerial volumeSerial)
{
  return QStringLiteral("usn-volume-v1:%1")
    .arg(static_cast<qulonglong>(volumeSerial), 16, 16, QLatin1Char('0'));
}

CandidateQueue::CandidateQueue(int capacity): m_capacity(static_cast<std::size_t>(qMax(1, capacity)))
{}

void CandidateQueue::setCapacity(int capacity)
{
  QMutexLocker locker(&m_mutex);
  m_capacity = static_cast<std::size_t>(qMax(1, capacity));
}

void CandidateQueue::setProducerCount(int producerCount){
  QMutexLocker locker(&m_mutex);
  m_activeProducers = qMax(0, producerCount);
  if (m_activeProducers == 0)
  {
    m_notEmpty.wakeAll();
  }
}

bool CandidateQueue::push(
  DiscoveredCandidate candidate,
  dedup::WorkScheduler::DescriptorLease descriptorLease,
  const std::atomic_bool* cancelRequested){
  if (!descriptorLease)
  {
    return false;
  }
  QMutexLocker locker(&m_mutex);
  while (!m_closed && m_queue.size() >= m_capacity)
  {
    if (cancelRequested != nullptr && cancelRequested->load())
    {
      return false;
    }
    m_notFull.wait(&m_mutex, 50);
  }

  if (m_closed || (cancelRequested != nullptr && cancelRequested->load()))
  {
    return false;
  }

  m_queue.push_back(QueuedCandidate{std::move(candidate), std::move(descriptorLease)});
  m_notEmpty.wakeOne();
  return true;
}

CandidateQueuePopResult CandidateQueue::pop(
  DiscoveredCandidate* outCandidate,
  dedup::WorkScheduler::DescriptorLease* outDescriptorLease,
  int timeoutMs){
  if (outCandidate == nullptr || outDescriptorLease == nullptr)
  {
    return CandidateQueuePopResult::Drained;
  }

  QMutexLocker locker(&m_mutex);
  while (m_queue.empty() && m_activeProducers > 0 && !m_closed)
  {
    m_notEmpty.wait(&m_mutex, qMax(1, timeoutMs));
    if (m_queue.empty() && m_activeProducers > 0 && !m_closed)
    {
      return CandidateQueuePopResult::Timeout;
    }
  }

  if (m_queue.empty())
  {
    return CandidateQueuePopResult::Drained;
  }

  *outCandidate = std::move(m_queue.front().candidate);
  *outDescriptorLease = std::move(m_queue.front().descriptorLease);
  m_queue.pop_front();
  m_notFull.wakeOne();
  return CandidateQueuePopResult::Candidate;
}

void CandidateQueue::producerFinished(){
  QMutexLocker locker(&m_mutex);
  if (m_activeProducers > 0)
  {
    m_activeProducers -= 1;
  }
  m_notEmpty.wakeAll();
}

void CandidateQueue::close(){
  QMutexLocker locker(&m_mutex);
  m_closed = true;
  m_notEmpty.wakeAll();
  m_notFull.wakeAll();
}

[[nodiscard]] std::optional<MaterializedJournalReplay> loadMaterializedJournalReplay(
  const QSqlDatabase& database,
  const dedup::JournalMaterializationWitness& witness,
  const ScanJournalBaseline& baseline,
  const int maximumRows,
  QString* error)
{
  const auto fail = [&](const QString& message) -> std::optional<MaterializedJournalReplay> {
    if (error != nullptr)
    {
      *error = message;
    }
    return std::nullopt;
  };
  if (witness.sessionId <= 0 || witness.volumeKey.isEmpty()
      || witness.generation <= 0 || witness.initialCursorUsn < 0
      || baseline.cursorUsn < witness.initialCursorUsn
      || baseline.cursorUsn >= witness.materializedCursorUsn || maximumRows <= 0
      || maximumRows > dedup::kMaximumJournalPageRecords
      || baseline.durableVolumeKey != witness.volumeKey
      || witness.materializedCursorUsn > witness.fixedFenceUsn
      || witness.fixedFenceUsn > baseline.state.nextUsn
      || witness.volumeSerial != dedup::volumeSerialBytes(baseline.state.volumeSerial)
      || witness.journalId != dedup::volumeSerialBytes(baseline.state.journalId))
  {
    return std::nullopt;
  }

  // Do not advance an empty page from an old witness after the materializer
  // has moved the live row.  In particular, this prevents an ABA volume or a
  // newer materialization cursor from being mistaken for a proved no-op.
  QSqlQuery liveWitness(database);
  if (!liveWitness.prepare(QStringLiteral(
        "SELECT witness.generation,witness.authorization_epoch,witness.configuration_digest,"
        "witness.volume_serial,witness.journal_id,witness.fixed_fence_usn,"
        "witness.initial_cursor_usn,witness.materialized_cursor_usn,"
        "witness.all_obligations_owned,volumes.volume_serial,volumes.journal_id,"
        "session.generation,session.configuration_digest,session.authorization_epoch "
        "FROM scan_discovery_journal_materialization_witness AS witness "
        "JOIN scan_discovery_volumes AS volumes "
        "ON volumes.session_id=witness.session_id AND volumes.volume_key=witness.volume_key "
        "JOIN scan_discovery_sessions AS session ON session.id=witness.session_id "
        "WHERE witness.session_id=? AND witness.volume_key=? "
        "AND volumes.journal_supported=1 AND session.state NOT IN (5,6)")))
  {
    return fail(liveWitness.lastError().text());
  }
  liveWitness.addBindValue(witness.sessionId);
  liveWitness.addBindValue(witness.volumeKey);
  if (!liveWitness.exec())
  {
    return fail(liveWitness.lastError().text());
  }
  if (!liveWitness.next())
  {
    return fail(QStringLiteral("The materialized journal replay no longer has an active session and volume."));
  }
  const auto liveMatchesWitness = [&]() {
    return liveWitness.value(0).toInt() == witness.generation
      && liveWitness.value(1).toULongLong() == witness.authorizationEpoch
      && liveWitness.value(2).toByteArray() == witness.configurationDigest
      && liveWitness.value(3).toByteArray() == witness.volumeSerial
      && liveWitness.value(4).toByteArray() == witness.journalId
      && liveWitness.value(5).toLongLong() == witness.fixedFenceUsn
      && liveWitness.value(6).toLongLong() == witness.initialCursorUsn
      // The materializer may have advanced after this immutable snapshot was
      // read.  That is ordinary progress, not an ABA identity failure.  The
      // queue query below remains capped at the caller's witness cursor.
      && liveWitness.value(7).toLongLong() >= witness.materializedCursorUsn
      && liveWitness.value(9).toByteArray() == witness.volumeSerial
      && liveWitness.value(10).toByteArray() == witness.journalId
      && liveWitness.value(11).toInt() == witness.generation
      && liveWitness.value(12).toByteArray() == witness.configurationDigest
      && liveWitness.value(13).toULongLong() == witness.authorizationEpoch;
  };
  if (!liveMatchesWitness())
  {
    return fail(QStringLiteral("The materialized journal witness changed while it was being replayed."));
  }

  struct QueueRow final
  {
    qint64 id = 0;
    qint64 usn = 0;
    std::uint32_t nativeReasons = 0;
    QByteArray fileId;
    QByteArray parentFileId;
    QByteArray oldPathKey;
    QByteArray newPathKey;
    int changeKind = 0;
  };
  QVector<QueueRow> queueRows;
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "SELECT queue.id,queue.usn,queue.reason_mask,queue.file_id,queue.parent_file_id,"
        "queue.old_path_key,queue.new_path_key,queue.change_kind "
        "FROM scan_change_queue AS queue INDEXED BY idx_scan_change_queue_pending "
        "WHERE queue.session_id=? AND queue.volume_key=? AND queue.state=0 "
        "AND queue.usn>=? AND queue.usn<? ORDER BY queue.usn,queue.id LIMIT ?")))
  {
    return fail(query.lastError().text());
  }
  query.addBindValue(witness.sessionId);
  query.addBindValue(witness.volumeKey);
  query.addBindValue(baseline.cursorUsn);
  query.addBindValue(witness.materializedCursorUsn);
  query.addBindValue(maximumRows + 1);
  if (!query.exec())
  {
    return fail(query.lastError().text());
  }
  while (query.next())
  {
    bool reasonOk = false;
    const qulonglong reason = query.value(2).toULongLong(&reasonOk);
    if (!reasonOk || reason > std::numeric_limits<std::uint32_t>::max())
    {
      return fail(QStringLiteral("A materialized journal row has an invalid native reason mask."));
    }
    QueueRow row;
    row.id = query.value(0).toLongLong();
    row.usn = query.value(1).toLongLong();
    row.nativeReasons = static_cast<std::uint32_t>(reason);
    row.fileId = query.value(3).toByteArray();
    row.parentFileId = query.value(4).toByteArray();
    row.oldPathKey = query.value(5).toByteArray();
    row.newPathKey = query.value(6).toByteArray();
    row.changeKind = query.value(7).toInt();
    if (row.id <= 0 || row.usn < baseline.cursorUsn
        || row.usn >= witness.materializedCursorUsn || row.fileId.size() != 16
        || row.parentFileId.size() != 16)
    {
      return fail(QStringLiteral("A materialized journal row has an invalid immutable descriptor."));
    }
    queueRows.push_back(std::move(row));
  }
  if (query.lastError().isValid())
  {
    return fail(query.lastError().text());
  }
  query.finish();

  MaterializedJournalReplay replay;
  replay.page.journal = baseline.state;
  replay.page.checkpoint = {baseline.state.journalId, witness.materializedCursorUsn};
  const auto nativeFallback = [&](const qsizetype rowIndex) {
    const qint64 firstUsn = queueRows.at(rowIndex).usn;
    qint64 cutoff = witness.materializedCursorUsn;
    for (qsizetype nextIndex = rowIndex + 1; nextIndex < queueRows.size(); ++nextIndex)
    {
      if (queueRows.at(nextIndex).usn > firstUsn)
      {
        cutoff = queueRows.at(nextIndex).usn;
        break;
      }
    }
    MaterializedJournalReplay bounded;
    bounded.page.journal = baseline.state;
    bounded.page.checkpoint = {baseline.state.journalId, cutoff};
    bounded.page.complete = false;
    bounded.nativeFallback = true;
    return bounded;
  };

  const auto decodePathKey = [](const QByteArray& key) -> std::optional<QString> {
    if (key.isEmpty())
    {
      return QString{};
    }
    if (key.size() < 4 || key.constData()[0] != 'W' || key.constData()[1] != 'L'
        || static_cast<unsigned char>(key.constData()[2]) != 1
        || (static_cast<unsigned char>(key.constData()[3]) != 1
            && static_cast<unsigned char>(key.constData()[3]) != 2)
        || ((key.size() - 4) % 2) != 0)
    {
      return std::nullopt;
    }
    const qsizetype units = (key.size() - 4) / 2;
    QString path;
    path.resize(units);
    for (qsizetype index = 0; index < units; ++index)
    {
      const auto low = static_cast<unsigned char>(key.at(4 + index * 2));
      const auto high = static_cast<unsigned char>(key.at(5 + index * 2));
      path[index] = QChar(static_cast<ushort>(low | (high << 8)));
    }
    const auto parsed = dedup::parseWindowsAbsoluteLocator(QStringView(path));
    if (!parsed || parsed->binaryKey() != key)
    {
      return std::nullopt;
    }
    return parsed->lexical();
  };

  const auto rawKinds = [](const std::uint32_t reasons) {
    dedup::UsnChangeKind kinds = dedup::UsnChangeKind::None;
    constexpr std::uint32_t kDataChangeMask =
      0x00000001U | 0x00000002U | 0x00000004U | 0x00000010U | 0x00000020U
      | 0x00000040U | 0x00200000U;
    if ((reasons & kDataChangeMask) != 0U)
    {
      kinds |= dedup::UsnChangeKind::DataChange;
    }
    if ((reasons & 0x00000100U) != 0U)
    {
      kinds |= dedup::UsnChangeKind::Create;
    }
    if ((reasons & 0x00000200U) != 0U)
    {
      kinds |= dedup::UsnChangeKind::Delete;
    }
    if ((reasons & 0x00001000U) != 0U)
    {
      kinds |= dedup::UsnChangeKind::RenameFrom;
    }
    if ((reasons & 0x00002000U) != 0U)
    {
      kinds |= dedup::UsnChangeKind::RenameTo;
    }
    return kinds;
  };

  struct ProofRow final
  {
    QByteArray pathKey;
    qint64 usn = 0;
    int operation = 0;
    int disposition = 0;
    qint64 candidateId = 0;
    int candidateKind = 0;
  };

  enum class RowReplayState : std::uint8_t
  {
    Ready,
    Deferred,
    Fallback,
  };

  const auto replayRow = [&](const QueueRow& row,
                             ResolvedJournalChange* resolved) -> RowReplayState {
    if (row.changeKind != 1 || row.newPathKey.isEmpty())
    {
      return RowReplayState::Fallback;
    }
    const auto oldPath = decodePathKey(row.oldPathKey);
    const auto newPath = decodePathKey(row.newPathKey);
    if (!oldPath || !newPath || newPath->isEmpty())
    {
      return RowReplayState::Fallback;
    }

    QSqlQuery proof(database);
    if (!proof.prepare(QStringLiteral(
          "SELECT path_key,usn,operation,disposition,candidate_id,candidate_kind "
          "FROM scan_discovery_journal_materialization_dispositions "
          "WHERE session_id=? AND volume_key=? AND queue_id=? "
          "ORDER BY path_key,operation LIMIT 3")))
    {
      if (error != nullptr)
      {
        *error = proof.lastError().text();
      }
      return RowReplayState::Fallback;
    }
    proof.addBindValue(witness.sessionId);
    proof.addBindValue(witness.volumeKey);
    proof.addBindValue(row.id);
    if (!proof.exec())
    {
      if (error != nullptr)
      {
        *error = proof.lastError().text();
      }
      return RowReplayState::Fallback;
    }
    QVector<ProofRow> proofs;
    while (proof.next())
    {
      proofs.push_back(ProofRow{
        .pathKey = proof.value(0).toByteArray(),
        .usn = proof.value(1).toLongLong(),
        .operation = proof.value(2).toInt(),
        .disposition = proof.value(3).toInt(),
        .candidateId = proof.value(4).toLongLong(),
        .candidateKind = proof.value(5).toInt(),
      });
    }
    if (proof.lastError().isValid())
    {
      if (error != nullptr)
      {
        *error = proof.lastError().text();
      }
      return RowReplayState::Fallback;
    }
    proof.finish();
    if (proofs.size() != 1)
    {
      return RowReplayState::Fallback;
    }
    const ProofRow& owner = proofs.constFirst();
    if (owner.usn != row.usn || owner.pathKey != row.newPathKey
        || owner.disposition != static_cast<int>(dedup::JournalMaterializationDisposition::OwnedValidation)
        || owner.candidateKind
             != static_cast<int>(dedup::JournalMaterializationCandidateKind::JournalCandidateLane)
        || (owner.operation != static_cast<int>(dedup::JournalMaterializationOperation::Add)
            && owner.operation != static_cast<int>(dedup::JournalMaterializationOperation::Modify)))
    {
      return RowReplayState::Fallback;
    }

    QSqlQuery candidate(database);
    if (!candidate.prepare(QStringLiteral(
          "SELECT path,path_key,media_type,attributes,state,source_usn,file_id,parent_file_id,"
          "volume_serial,parent_volume_serial "
          "FROM scan_discovery_journal_candidates "
          "WHERE id=? AND session_id=? AND generation=? AND volume_key=? "
          "AND source_usn=? AND file_id=? AND operation=? AND path_key=?")))
    {
      if (error != nullptr)
      {
        *error = candidate.lastError().text();
      }
      return RowReplayState::Fallback;
    }
    candidate.addBindValue(owner.candidateId);
    candidate.addBindValue(witness.sessionId);
    candidate.addBindValue(witness.generation);
    candidate.addBindValue(witness.volumeKey);
    candidate.addBindValue(row.usn);
    candidate.addBindValue(row.fileId);
    candidate.addBindValue(owner.operation);
    candidate.addBindValue(row.newPathKey);
    if (!candidate.exec())
    {
      if (error != nullptr)
      {
        *error = candidate.lastError().text();
      }
      return RowReplayState::Fallback;
    }
    if (!candidate.next())
    {
      return RowReplayState::Fallback;
    }
    if (candidate.lastError().isValid())
    {
      if (error != nullptr)
      {
        *error = candidate.lastError().text();
      }
      return RowReplayState::Fallback;
    }
    const QString candidatePath = candidate.value(0).toString();
    const QByteArray candidatePathKey = candidate.value(1).toByteArray();
    const auto parsedCandidatePath = dedup::parseWindowsAbsoluteLocator(QStringView(candidatePath));
    if (!parsedCandidatePath || parsedCandidatePath->binaryKey() != candidatePathKey
        || candidatePathKey != row.newPathKey
        || candidate.value(5).toLongLong() != row.usn
        || candidate.value(6).toByteArray() != row.fileId
        || candidate.value(7).toByteArray() != row.parentFileId
        || candidate.value(8).toByteArray() != witness.volumeSerial
        || candidate.value(9).toByteArray() != witness.volumeSerial)
    {
      return RowReplayState::Fallback;
    }
    const int candidateState = candidate.value(4).toInt();
    if (candidateState == static_cast<int>(dedup::JournalCandidateState::Leased))
    {
      return RowReplayState::Deferred;
    }
    if (candidateState != static_cast<int>(dedup::JournalCandidateState::Pending))
    {
      return RowReplayState::Fallback;
    }

    ResolvedJournalChange next;
    next.volumeKey = witness.volumeKey;
    next.schedulerScopeIndex = baseline.schedulerScopeIndex;
    next.change.key.volumeSerial = baseline.state.volumeSerial;
    next.change.parentKey.volumeSerial = baseline.state.volumeSerial;
    if (!dedup::fileIdFromBytes(row.fileId, &next.change.key.fileId)
        || !dedup::fileIdFromBytes(row.parentFileId, &next.change.parentKey.fileId))
    {
      return RowReplayState::Fallback;
    }
    next.change.usn = row.usn;
    next.change.nativeReasons = row.nativeReasons;
    next.change.kinds = rawKinds(row.nativeReasons);
    if (next.change.kinds == dedup::UsnChangeKind::None)
    {
      return RowReplayState::Fallback;
    }
    next.change.fileAttributes = candidate.value(3).toUInt();
    next.indexedPath = *oldPath;
    next.indexedInScope = !next.indexedPath.isEmpty();
    next.resolvedPath = parsedCandidatePath->lexical();
    next.resolvedInScope = true;
    next.currentMediaFile = true;
    next.mediaType = static_cast<dedup::MediaType>(candidate.value(2).toInt());
    *resolved = std::move(next);
    return RowReplayState::Ready;
  };

  if (queueRows.isEmpty())
  {
    if (!witness.allObligationsOwned)
    {
      MaterializedJournalReplay bounded;
      bounded.page.journal = baseline.state;
      bounded.page.checkpoint = {baseline.state.journalId, witness.materializedCursorUsn};
      bounded.page.complete = false;
      bounded.nativeFallback = true;
      return bounded;
    }
    replay.page.recordsRead = 0;
    replay.page.complete = replay.page.checkpoint.nextUsn == witness.fixedFenceUsn;
    return replay;
  }

  QSet<QString> seenCanonicalPaths;
  qint64 lastIncludedUsn = std::numeric_limits<qint64>::min();
  for (qsizetype rowIndex = 0; rowIndex < queueRows.size(); ++rowIndex)
  {
    const QueueRow& row = queueRows.at(rowIndex);
    if (replay.resolved.changes.size() >= maximumRows)
    {
      if (row.usn == lastIncludedUsn)
      {
        return fail(QStringLiteral("A journal USN group exceeds the bounded replay allowance."));
      }
      replay.page.checkpoint.nextUsn = row.usn;
      break;
    }
    QSet<QString> rowCanonicalPaths;
    bool stopAtPrefixBoundary = false;
    for (const QByteArray& pathKey : {row.oldPathKey, row.newPathKey})
    {
      if (pathKey.isEmpty())
      {
        continue;
      }
      const auto decoded = decodePathKey(pathKey);
      if (!decoded || decoded->isEmpty())
      {
        if (!replay.resolved.changes.isEmpty() && row.usn > lastIncludedUsn)
        {
          replay.page.checkpoint.nextUsn = row.usn;
          stopAtPrefixBoundary = true;
          break;
        }
        return nativeFallback(rowIndex);
      }
      const QString canonicalPath = dedup::normalizePathForCompare(*decoded);
      if (canonicalPath.isEmpty())
      {
        if (!replay.resolved.changes.isEmpty() && row.usn > lastIncludedUsn)
        {
          replay.page.checkpoint.nextUsn = row.usn;
          stopAtPrefixBoundary = true;
          break;
        }
        return nativeFallback(rowIndex);
      }
      rowCanonicalPaths.insert(canonicalPath);
    }
    if (stopAtPrefixBoundary)
    {
      break;
    }
    if (rowCanonicalPaths.isEmpty())
    {
      if (!replay.resolved.changes.isEmpty() && row.usn > lastIncludedUsn)
      {
        replay.page.checkpoint.nextUsn = row.usn;
        break;
      }
      return nativeFallback(rowIndex);
    }
    bool repeatedPath = false;
    for (const QString& canonicalPath : std::as_const(rowCanonicalPaths))
    {
      repeatedPath = repeatedPath || seenCanonicalPaths.contains(canonicalPath);
    }
    if (repeatedPath && row.usn > lastIncludedUsn)
    {
      replay.page.checkpoint.nextUsn = row.usn;
      break;
    }

    ResolvedJournalChange resolved;
    const RowReplayState replayState = replayRow(row, &resolved);
    if (replayState != RowReplayState::Ready)
    {
      if (replayState == RowReplayState::Deferred
          && (replay.resolved.changes.isEmpty() || row.usn == lastIncludedUsn))
      {
        // A USN group is indivisible. If any member already has a validator,
        // retain the whole page rather than falling back to a native read
        // which would try to acquire that member a second time.
        replay.deferred = true;
        replay.page.checkpoint.nextUsn = baseline.cursorUsn;
        replay.page.complete = false;
        return replay;
      }
      if (!replay.resolved.changes.isEmpty() && row.usn > lastIncludedUsn)
      {
        replay.page.checkpoint.nextUsn = row.usn;
        break;
      }
      return nativeFallback(rowIndex);
    }
    replay.page.changes.push_back(resolved.change);
    replay.resolved.changes.push_back(std::move(resolved));
    for (const QString& canonicalPath : std::as_const(rowCanonicalPaths))
    {
      seenCanonicalPaths.insert(canonicalPath);
    }
    lastIncludedUsn = row.usn;
  }

  if (replay.resolved.changes.isEmpty())
  {
    return std::nullopt;
  }
  replay.page.recordsRead = replay.page.changes.size();
  replay.page.complete = replay.page.checkpoint.nextUsn == witness.fixedFenceUsn;
  replay.resolved.relevantOrAmbiguousChange = true;
  return replay;
}

[[nodiscard]] JournalPageResolutionResult resolveJournalPage(
  const QSqlDatabase& db,
  const dedup::UsnReadPage& page,
  const JournalPageResolutionInputs& inputs)
{
  JournalPageResolutionResult result;
  const auto& baseline = inputs.baseline;
  const auto& normalizedScopePrefixes = inputs.normalizedScopePrefixes;
  const auto& normalizedExcludedScopePrefixes = inputs.normalizedExcludedScopePrefixes;
  const auto& workScheduler = inputs.workScheduler;
  const auto& operationHandleBudget = inputs.handleBudget;
  const qsizetype journalScopeIndex = baseline.schedulerScopeIndex;
  const auto cancellationRequested = [&]() {
    return inputs.nativeOptions.stopToken.stop_requested()
      || (inputs.nativeOptions.cancellationToken
          && inputs.nativeOptions.cancellationToken->load(std::memory_order_acquire))
      || (inputs.scanControl && (inputs.scanControl->cancellationRequested()
          || inputs.scanControl->authorizationEpoch() != inputs.authorizationEpoch))
      || (inputs.authorizationSnapshot
          && inputs.authorizationSnapshot->authorizationEpoch() != inputs.authorizationEpoch);
  };
  if (cancellationRequested())
  {
    result.cancelled = true;
    return result;
  }
  QSqlQuery indexedIdentityQuery(db);
  const QString indexedIdentitySql = QStringLiteral(
    "SELECT dir.dir_path || files.leaf_name "
    "FROM files "
    "JOIN file_directories AS dir ON dir.dir_id = files.dir_id "
    "WHERE files.volume_serial = ? AND files.physical_file_id = ? "
    // SQLite does not infer these from bound identity parameters. Spell out
    // the partial-index predicate or every resolved journal event can scan
    // the full files table instead of its small physical-alias range.
    "AND files.volume_serial <> 0 AND length(files.physical_file_id) = 16 AND "
    "EXISTS (SELECT 1 FROM scan_runs WHERE scan_runs.id = files.last_seen_run "
    "AND scan_runs.finished_ms > 0) ORDER BY dir.dir_key, files.leaf_name, files.file_id");
  if (inputs.observeIdentityLookupSql)
  {
    inputs.observeIdentityLookupSql(indexedIdentitySql);
  }
  if (!indexedIdentityQuery.prepare(indexedIdentitySql))
  {
    result.errorMessage = indexedIdentityQuery.lastError().text();
    if (result.errorMessage.isEmpty())
    {
      result.errorMessage =
        QStringLiteral("The journal page could not be matched against the scan index.");
    }
    return result;
  }

  struct CoalescedJournalChange
  {
    dedup::UsnChangeRecord latest;
    std::optional<dedup::UsnChangeRecord> renameFrom;
  };
  QVector<CoalescedJournalChange> coalescedChanges;
  coalescedChanges.reserve(static_cast<qsizetype>(page.changes.size()));
  QHash<QByteArray, qsizetype> coalescedIndex;
  for (const dedup::UsnChangeRecord& change : page.changes)
  {
    QByteArray identityKey = dedup::volumeSerialBytes(change.key.volumeSerial);
    identityKey.append(dedup::fileIdBytes(change.key.fileId));
    const auto existing = coalescedIndex.constFind(identityKey);
    if (existing == coalescedIndex.cend())
    {
      coalescedIndex.insert(identityKey, coalescedChanges.size());
      coalescedChanges.push_back(CoalescedJournalChange{
        .latest = change,
        .renameFrom =
          dedup::hasUsnChangeKind(change.kinds, dedup::UsnChangeKind::RenameFrom)
            ? std::optional<dedup::UsnChangeRecord>{change}
            : std::nullopt,
      });
      continue;
    }
    CoalescedJournalChange& aggregate = coalescedChanges[existing.value()];
    dedup::UsnChangeRecord& retained = aggregate.latest;
    const std::uint32_t combinedReasons = retained.nativeReasons | change.nativeReasons;
    const dedup::UsnChangeKind combinedKinds = retained.kinds | change.kinds;
    if (dedup::hasUsnChangeKind(change.kinds, dedup::UsnChangeKind::RenameFrom))
    {
      aggregate.renameFrom = change;
    }
    if (change.usn >= retained.usn)
    {
      retained = change;
    }
    retained.nativeReasons = combinedReasons;
    retained.kinds = combinedKinds;
  }

  for (const CoalescedJournalChange& aggregate : std::as_const(coalescedChanges))
  {
    const dedup::UsnChangeRecord& change = aggregate.latest;
    if (cancellationRequested())
    {
      result.cancelled = true;
      return result;
    }

    const bool directoryChange =
      (change.fileAttributes & dedup::kNativeFileAttributeDirectory) != 0U;
    const auto pathUnderExclusion = [&](const QString& path, const bool directory) {
      return directory
               ? directoryUnderAnyScope(path, normalizedExcludedScopePrefixes)
               : pathUnderAnyScope(path, normalizedExcludedScopePrefixes);
    };

    QString indexedPath;
    QStringList indexedIdentityPaths;
    indexedIdentityQuery.bindValue(
      0, dedup::unsignedIdentityValueToSqlInteger(change.key.volumeSerial));
    indexedIdentityQuery.bindValue(1, dedup::fileIdBytes(change.key.fileId));
    if (!indexedIdentityQuery.exec())
    {
      result.errorMessage = indexedIdentityQuery.lastError().text();
      if (result.errorMessage.isEmpty())
      {
        result.errorMessage =
          QStringLiteral("The journal page could not be matched against the scan index.");
      }
      indexedIdentityQuery.finish();
      return result;
    }
    while (indexedIdentityQuery.next())
    {
      const QString path = indexedIdentityQuery.value(0).toString();
      if (!path.isEmpty())
      {
        indexedIdentityPaths.push_back(path);
        if (indexedPath.isEmpty())
        {
          indexedPath = path;
        }
      }
    }
    indexedIdentityQuery.finish();

    const auto pathIsInCurrentScope = [&](const QString& path, const bool directory) {
      return !path.isEmpty() && pathUnderAnyScope(path, normalizedScopePrefixes)
             && !pathUnderExclusion(path, directory);
    };
    const bool indexedInCurrentScope = std::any_of(
      indexedIdentityPaths.cbegin(),
      indexedIdentityPaths.cend(),
      [&pathIsInCurrentScope](const QString& path) {
        return pathIsInCurrentScope(path, false);
      });

    const auto resolveIdentity = [&](const dedup::VolumeFileId& identity) -> QString {
      BoundedUsnResult scheduled = executeScheduledUsn(
        workScheduler,
        operationHandleBudget,
        journalScopeIndex,
        inputs.nativeOptions,
        makeUsnResolveRequest(dedup::nativePath(baseline.representativeScope), identity));
      if (scheduled.cancelled() || cancellationRequested())
      {
        return {};
      }
      auto* value = std::get_if<UsnResolveResult>(&scheduled.value);
      if (!scheduled.completed() || value == nullptr || !*value)
      {
        return {};
      }
      return nativePathToQString(**value);
    };

    QString renameFromPath;
    if (aggregate.renameFrom.has_value())
    {
      const QString oldParent = resolveIdentity(aggregate.renameFrom->parentKey);
      if (!oldParent.isEmpty())
      {
        renameFromPath = nativePathToQString(
          dedup::nativePath(oldParent)
          / std::filesystem::path(aggregate.renameFrom->fileName));
      }
    }

    // The rename-from record is authoritative for the old locator when
    // it can be resolved. Include it in scope relevance even when the
    // physical-identity query returned no row (for example after a
    // cache row was pruned) and even when another hard-link alias
    // happened to sort first.
    const bool renameFromInCurrentScope =
      pathIsInCurrentScope(renameFromPath, directoryChange);
    const bool oldLocatorInCurrentScope = indexedInCurrentScope || renameFromInCurrentScope;

    QString resolvedPath;
    BoundedUsnResult scheduledResolved = executeScheduledUsn(
      workScheduler,
      operationHandleBudget,
      journalScopeIndex,
      inputs.nativeOptions,
      makeUsnResolveRequest(dedup::nativePath(baseline.representativeScope), change.key));
    if (scheduledResolved.cancelled() || cancellationRequested())
    {
      result.cancelled = true;
      return result;
    }
    auto* scheduledResolvedValue = std::get_if<UsnResolveResult>(&scheduledResolved.value);
    UsnResolveResult resolved =
      scheduledResolved.completed() && scheduledResolvedValue != nullptr
        ? std::move(*scheduledResolvedValue)
        : UsnResolveResult(
            std::unexpected(
              dedup::UsnJournalError{dedup::UsnJournalErrorCode::VolumeUnavailable, 0}));
    if (resolved)
    {
      resolvedPath = nativePathToQString(*resolved);
    }
    else
    {
      BoundedUsnResult scheduledParent = executeScheduledUsn(
        workScheduler,
        operationHandleBudget,
        journalScopeIndex,
        inputs.nativeOptions,
        makeUsnResolveRequest(
          dedup::nativePath(baseline.representativeScope), change.parentKey));
      if (scheduledParent.cancelled() || cancellationRequested())
      {
        result.cancelled = true;
        return result;
      }
      auto* scheduledParentValue = std::get_if<UsnResolveResult>(&scheduledParent.value);
      UsnResolveResult resolvedParent =
        scheduledParent.completed() && scheduledParentValue != nullptr
          ? std::move(*scheduledParentValue)
          : UsnResolveResult(
              std::unexpected(
                dedup::UsnJournalError{dedup::UsnJournalErrorCode::VolumeUnavailable, 0}));
      if (resolvedParent)
      {
        resolvedPath =
          nativePathToQString(*resolvedParent / std::filesystem::path(change.fileName));
      }
    }

    QString provenDirectoryPath;
    dedup::VolumeFileId provenDirectoryIdentity;
    if (directoryChange && !resolvedPath.isEmpty())
    {
      provenDirectoryPath = resolvedPath;
      provenDirectoryIdentity = change.key;
    }
    else
    {
      const QString resolvedParentPath = resolveIdentity(change.parentKey);
      if (!resolvedParentPath.isEmpty())
      {
        provenDirectoryPath = resolvedParentPath;
        provenDirectoryIdentity = change.parentKey;
      }
    }

    if (resolvedPath.isEmpty() && !oldLocatorInCurrentScope)
    {
      // A deleted file whose NTFS id no longer resolves and that has no cache
      // row left nothing to retire (128-bit ids are never reused). Treating it
      // as ambiguous restarted the whole scope for every vanished temp folder.
      if (!directoryChange && indexedIdentityPaths.isEmpty() && !aggregate.renameFrom.has_value()
          && dedup::hasUsnChangeKind(change.kinds, dedup::UsnChangeKind::Delete))
      {
        continue;
      }
      result.relevantOrAmbiguousChange = true;
      result.changes.push_back(ResolvedJournalChange{
        .change = change,
        .indexedIdentityPaths = indexedIdentityPaths,
        .renameFromPath = renameFromPath,
        .provenDirectoryPath = provenDirectoryPath,
        .provenDirectoryIdentity = provenDirectoryIdentity,
        .directoryChange = directoryChange,
        .schedulerScopeIndex = journalScopeIndex,
        .volumeKey = inputs.authorizedVolumeKey,
      });
      continue;
    }
    const bool resolvedInCurrentScope =
      !resolvedPath.isEmpty() && pathUnderAnyScope(resolvedPath, normalizedScopePrefixes)
      && !pathUnderExclusion(resolvedPath, directoryChange);
    const bool deletionChange =
      dedup::hasUsnChangeKind(change.kinds, dedup::UsnChangeKind::Delete);
    const bool tombstoneInCurrentScope =
      deletionChange && resolvedInCurrentScope && !directoryChange;
    if (tombstoneInCurrentScope && indexedPath.isEmpty())
    {
      indexedPath = resolvedPath;
    }
    const bool effectiveIndexedInCurrentScope =
      indexedInCurrentScope || tombstoneInCurrentScope;
    dedup::MediaType changedMediaType = dedup::MediaType::Photo;
    const bool currentMediaFile =
      resolvedInCurrentScope && !directoryChange && !deletionChange
      && classifyMediaPath(resolvedPath, inputs.mediaMode, &changedMediaType);
    if (
      oldLocatorInCurrentScope || (resolvedInCurrentScope && directoryChange)
      || currentMediaFile)
    {
      result.relevantOrAmbiguousChange = true;
      result.changes.push_back(ResolvedJournalChange{
        .change = change,
        .indexedPath = indexedPath,
        .indexedIdentityPaths = indexedIdentityPaths,
        .renameFromPath = renameFromPath,
        .resolvedPath = resolvedPath,
        .provenDirectoryPath = provenDirectoryPath,
        .provenDirectoryIdentity = provenDirectoryIdentity,
        .mediaType = changedMediaType,
        .indexedInScope = oldLocatorInCurrentScope || effectiveIndexedInCurrentScope,
        .resolvedInScope = resolvedInCurrentScope,
        .currentMediaFile = currentMediaFile,
        .directoryChange = directoryChange,
        .schedulerScopeIndex = journalScopeIndex,
        .volumeKey = inputs.authorizedVolumeKey,
      });
    }
  }

  // A cancellation or epoch mutation during the final parent resolution must
  // not turn a partial resolution prefix into a publishable journal page.
  result.cancelled = cancellationRequested();
  return result;
}

[[nodiscard]] JournalPlanMaterializationResult materializeJournalPlan(
  JournalPlanMaterializationInputs inputs)
{
  JournalPlanMaterializationResult result;
  result.deferred = true;
  const auto cancelled = [&]() {
    return inputs.nativeOptions.stopToken.stop_requested()
      || (inputs.nativeOptions.cancellationToken
          && inputs.nativeOptions.cancellationToken->load(std::memory_order_acquire))
      || (inputs.scanControl && (inputs.scanControl->cancellationRequested()
          || inputs.scanControl->pauseRequested.load(std::memory_order_acquire)
          || inputs.scanControl->authorizationEpoch() != inputs.identity.authorizationEpoch))
      || (inputs.authorizationSnapshot
          && inputs.authorizationSnapshot->authorizationEpoch()
               != inputs.identity.authorizationEpoch);
  };
  if (cancelled())
  {
    return result;
  }
  if (!inputs.writer || !inputs.scheduler || !inputs.authorizationSnapshot
      || inputs.sessionId <= 0 || inputs.identity.generation <= 0
      || inputs.identity.configurationDigest.isEmpty())
  {
    result.error = QStringLiteral("The journal materializer received an incomplete operation context.");
    return result;
  }
  if (inputs.baselines.isEmpty())
  {
    // Non-journal scans are already owned by the ordinary traversal fence.
    result.complete = true;
    result.deferred = false;
    return result;
  }

  const QString databasePath = inputs.databasePath.isEmpty()
    ? inputs.writer->databasePath() : inputs.databasePath;
  if (databasePath.isEmpty())
  {
    result.error = QStringLiteral("The journal materializer has no database path.");
    return result;
  }
  const QString connectionName =
    QStringLiteral("db_journal_materializer_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  ScopedSqlConnection connectionGuard(database, connectionName);
  database.setDatabaseName(databasePath);
  database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
  if (!database.open())
  {
    result.error = database.lastError().text();
    return result;
  }
  QString databaseError;
  if (!dedup::enableAndVerifyForeignKeys(database, &databaseError))
  {
    result.error = databaseError;
    return result;
  }
  {
    QSqlQuery pragma(database);
    pragma.exec(QStringLiteral("PRAGMA busy_timeout=50"));
    pragma.exec(QStringLiteral("PRAGMA query_only=ON"));
  }

  const auto& authorizedScopes = inputs.authorizationSnapshot->authorizedScopes();
  QVector<std::optional<dedup::JournalMaterializationWitness>> witnesses;
  witnesses.resize(inputs.baselines.size());
  QVector<bool> volumeNeedsMaterialization(inputs.baselines.size(), false);
  bool deferredVolume = false;
  for (qsizetype index = 0; index < inputs.baselines.size(); ++index)
  {
    const ScanJournalBaseline& baseline = inputs.baselines.at(index);
    QSqlQuery volume(database);
    volume.prepare(QStringLiteral(
      "SELECT journal_supported FROM scan_discovery_volumes "
      "WHERE session_id=? AND volume_key=? LIMIT 1"));
    volume.bindValue(0, inputs.sessionId);
    volume.bindValue(1, baseline.durableVolumeKey);
    if (!volume.exec())
    {
      result.error = volume.lastError().text();
      return result;
    }
    if (!volume.next() || !volume.value(0).toBool())
    {
      // Fallback/non-journal volumes are already covered by the ordinary
      // traversal producer.  captureJournalPlanFences intentionally never
      // creates a witness for them, so they must not hold this service open.
      continue;
    }
    volumeNeedsMaterialization[index] = true;
    QString error;
    witnesses[index] = dedup::DurableScanState::loadJournalMaterializationWitness(
      database, inputs.sessionId, baseline.durableVolumeKey, &error);
    if (!error.isEmpty())
    {
      result.error = error;
      return result;
    }
    if (!witnesses.at(index).has_value())
    {
      deferredVolume = true;
      continue;
    }
    const auto& witness = *witnesses.at(index);
    if (witness.sessionId != inputs.sessionId
        || witness.volumeKey != baseline.durableVolumeKey
        || witness.generation != inputs.identity.generation
        || witness.authorizationEpoch != inputs.identity.authorizationEpoch
        || witness.configurationDigest != inputs.identity.configurationDigest
        || witness.volumeSerial != dedup::volumeSerialBytes(baseline.state.volumeSerial)
        || witness.journalId != dedup::volumeSerialBytes(baseline.state.journalId)
        || witness.materializedCursorUsn > witness.fixedFenceUsn)
    {
      result.staleIdentity = true;
      return result;
    }
  }

  const auto eventKey = [](const dedup::DiscoveryChange& change) {
    QByteArray key = QByteArray::number(change.usn);
    const auto append = [&key](const QByteArray& value) {
      key.append(':');
      key.append(QByteArray::number(value.size()));
      key.append(':');
      key.append(value);
    };
    append(change.fileId);
    append(change.parentFileId);
    append(change.oldPathKey);
    append(change.newPathKey);
    return key;
  };
  const auto binaryPathKey = [](const QString& path) {
    return path.isEmpty()
      ? QByteArray{}
      : dedup::binaryPathKeyForDatabase(QStringView(path)).value_or(QByteArray{});
  };
  const auto toChange = [&](const ResolvedJournalChange& resolved) {
    return dedup::DiscoveryChange{
      .volumeKey = resolved.volumeKey,
      .usn = resolved.change.usn,
      .reasonMask = resolved.change.nativeReasons,
      .fileId = dedup::fileIdBytes(resolved.change.key.fileId),
      .parentFileId = dedup::fileIdBytes(resolved.change.parentKey.fileId),
      .oldPathKey = binaryPathKey(
        !resolved.renameFromPath.isEmpty() ? resolved.renameFromPath : resolved.indexedPath),
      .newPathKey = binaryPathKey(resolved.resolvedPath),
      .changeKind = resolved.directoryChange
        ? 4 : (resolved.currentMediaFile ? 1 : (resolved.indexedInScope ? 3 : 0)),
    };
  };
  const auto operationFor = [](const dedup::UsnChangeRecord& change) {
    if (dedup::hasUsnChangeKind(change.kinds, dedup::UsnChangeKind::RenameFrom)
        || dedup::hasUsnChangeKind(change.kinds, dedup::UsnChangeKind::RenameTo))
    {
      return dedup::JournalMaterializationOperation::Rename;
    }
    return dedup::hasUsnChangeKind(change.kinds, dedup::UsnChangeKind::Create)
      ? dedup::JournalMaterializationOperation::Add
      : dedup::JournalMaterializationOperation::Modify;
  };

  struct CommitReceipt final
  {
    std::optional<dedup::JournalMaterializationWitness> witness;
    qint64 discoveredCandidates = 0;
    bool deferred = false;
    QString error;
  };

  constexpr int kMaximumPagesPerService = 64;
  int committedPages = 0;
  qsizetype roundRobinStart = 0;
  // A deferred page means "not now" (storage reserve or admission refused);
  // re-submitting it in this loop hammered the writer until cancel. The
  // actor retries the service call after its 500 ms pause instead.
  while (committedPages < kMaximumPagesPerService && !cancelled() && !deferredVolume)
  {
    bool attemptedPage = false;
    bool allComplete = !deferredVolume;
    const qsizetype serviceStart = roundRobinStart;
    for (qsizetype offset = 0;
         offset < inputs.baselines.size() && committedPages < kMaximumPagesPerService;
         ++offset)
    {
      const qsizetype index = (serviceStart + offset) % inputs.baselines.size();
      if (!witnesses.at(index).has_value())
      {
        allComplete = allComplete && !volumeNeedsMaterialization.at(index);
        continue;
      }
      auto& witness = *witnesses[index];
      // A witness without an initial cursor (schema default -1) carries no
      // immutable-cursor proof.  Do not reinterpret its moving interval as a
      // new materialization job; the applied-cursor route stays authoritative.
      if (witness.initialCursorUsn < 0)
      {
        continue;
      }
      if (witness.materializedCursorUsn >= witness.fixedFenceUsn)
      {
        // A witness without an initial cursor remains ineligible for the
        // proof bit, but the applied-cursor closure can still proceed when
        // its captured interval is already exhausted.
        const bool witnessComplete = witness.materializedCursorUsn == witness.fixedFenceUsn;
        allComplete = allComplete && witnessComplete;
        continue;
      }
      allComplete = false;
      attemptedPage = true;
      const ScanJournalBaseline& baseline = inputs.baselines.at(index);
      if (baseline.schedulerScopeIndex < 0
          || baseline.schedulerScopeIndex >= static_cast<qsizetype>(authorizedScopes.size())
          || authorizedScopes.at(baseline.schedulerScopeIndex).kind()
               != dedup::PersistedScopeKind::Included)
      {
        deferredVolume = true;
        continue;
      }

      dedup::UsnReadOptions readOptions;
      readOptions.maxRecords = dedup::kMaximumJournalPageRecords;
      readOptions.maxBatches = 64;
      readOptions.maxBytes = 8ULL * 1024ULL * 1024ULL;
      readOptions.targetNextUsn = witness.fixedFenceUsn;
      BoundedUsnResult native = executeScheduledUsn(
        inputs.scheduler,
        inputs.authorizationSnapshot->handleBudget(),
        baseline.schedulerScopeIndex,
        inputs.nativeOptions,
        makeUsnReadRequest(
          dedup::nativePath(baseline.representativeScope),
          dedup::UsnCheckpoint{
            baseline.state.journalId, witness.materializedCursorUsn},
          readOptions));
      if (native.cancelled() || cancelled())
      {
        return result;
      }
      auto* nativeValue = std::get_if<UsnReadResult>(&native.value);
      if (!native.completed() || nativeValue == nullptr || !*nativeValue)
      {
        deferredVolume = true;
        continue;
      }
      dedup::UsnReadPage page = std::move(**nativeValue);
      const qint64 fromUsn = witness.materializedCursorUsn;
      const qint64 toUsn = page.checkpoint.nextUsn;
      if (dedup::volumeSerialBytes(page.checkpoint.journalId) != witness.journalId
          || toUsn <= fromUsn
          || toUsn > witness.fixedFenceUsn
          || page.changes.size() > dedup::kMaximumJournalPageRecords)
      {
        deferredVolume = true;
        continue;
      }

      JournalPageResolutionInputs resolutionInputs;
      resolutionInputs.baseline = baseline;
      resolutionInputs.authorizedVolumeKey = baseline.durableVolumeKey;
      resolutionInputs.normalizedScopePrefixes = inputs.normalizedScopePrefixes;
      resolutionInputs.normalizedExcludedScopePrefixes = inputs.normalizedExcludedScopePrefixes;
      resolutionInputs.mediaMode = inputs.mediaMode;
      resolutionInputs.workScheduler = inputs.scheduler;
      resolutionInputs.handleBudget = inputs.authorizationSnapshot->handleBudget();
      resolutionInputs.scanControl = inputs.scanControl;
      resolutionInputs.authorizationSnapshot = inputs.authorizationSnapshot;
      resolutionInputs.authorizationEpoch = inputs.identity.authorizationEpoch;
      resolutionInputs.nativeOptions = inputs.nativeOptions;
      JournalPageResolutionResult resolved =
        resolveJournalPage(database, page, resolutionInputs);
      if (resolved.cancelled || cancelled())
      {
        return result;
      }
      if (!resolved.errorMessage.isEmpty())
      {
        result.error = resolved.errorMessage;
        return result;
      }

      QVector<dedup::DiscoveryChange> queuedChanges;
      queuedChanges.reserve(resolved.changes.size());
      QVector<dedup::JournalCandidateRecord> candidates;
      QVector<QByteArray> candidateEventKeys;
      candidates.reserve(resolved.changes.size());
      candidateEventKeys.reserve(resolved.changes.size());
      for (const ResolvedJournalChange& change : std::as_const(resolved.changes))
      {
        const dedup::DiscoveryChange queued = toChange(change);
        queuedChanges.push_back(queued);
        const auto operation = operationFor(change.change);
        const bool eligible = change.currentMediaFile && !change.indexedInScope
          && !change.directoryChange
          && (operation == dedup::JournalMaterializationOperation::Add
              || operation == dedup::JournalMaterializationOperation::Modify)
          && !queued.newPathKey.isEmpty()
          && (queued.oldPathKey.isEmpty() || queued.oldPathKey == queued.newPathKey)
          && change.schedulerScopeIndex >= 0
          && change.schedulerScopeIndex < static_cast<qsizetype>(authorizedScopes.size());
        if (!eligible)
        {
          continue;
        }
        const auto& authorized = authorizedScopes.at(change.schedulerScopeIndex);
        if (authorized.kind() != dedup::PersistedScopeKind::Included
            || dedup::isIntrinsicProtectedRootFilesystemPath(
                 dedup::nativePath(change.resolvedPath)))
        {
          continue;
        }
        const QString relativePath =
          QDir(authorized.locator()).relativeFilePath(change.resolvedPath);
        if (relativePath.isEmpty() || relativePath == QStringLiteral(".")
            || relativePath.startsWith(QStringLiteral("../"))
            || relativePath.startsWith(QStringLiteral("..\\")))
        {
          continue;
        }
        const QByteArray volumeKey = dedup::volumeSerialBytes(change.change.key.volumeSerial);
        if (volumeKey.isEmpty() || volumeKey != baseline.durableVolumeKey)
        {
          continue;
        }
        candidateEventKeys.push_back(eventKey(queued));
        candidates.push_back(dedup::JournalCandidateRecord{
          .scopeOrdinal = static_cast<int>(change.schedulerScopeIndex),
          .volumeKey = volumeKey,
          .path = change.resolvedPath,
          .pathKey = queued.newPathKey,
          .relativePath = relativePath,
          .volumeSerial = dedup::volumeSerialBytes(change.change.key.volumeSerial),
          .fileId = dedup::fileIdBytes(change.change.key.fileId),
          .parentVolumeSerial = dedup::volumeSerialBytes(change.change.parentKey.volumeSerial),
          .parentFileId = dedup::fileIdBytes(change.change.parentKey.fileId),
          .mediaType = change.mediaType,
          .sizeBytes = 0,
          .fileCreatedMs = 0,
          .fileModifiedMs = 0,
          .fileAccessedMs = 0,
          .attributes = change.change.fileAttributes,
          .sourceUsn = change.change.usn,
          .operation = operation,
        });
      }

      const auto expectedWitness = witness;
      const QString operationId = inputs.operationId.isEmpty()
        ? QStringLiteral("journal-materializer:%1").arg(inputs.sessionId)
        : inputs.operationId;
      CommitReceipt receipt;
      try
      {
        receipt = inputs.writer->submitCancellable(
          [sessionId = inputs.sessionId,
           identity = inputs.identity,
           expectedWitness,
           fromUsn,
           toUsn,
           databasePath,
           queuedChanges = std::move(queuedChanges),
           candidates = std::move(candidates),
           candidateEventKeys = std::move(candidateEventKeys),
           eventKey,
           operationId](QSqlDatabase& writeDatabase) mutable {
            CommitReceipt committed;
            QString error;
            if (!dedup::DurableScanState::maintainStorageReserve(
                  databasePath,
                  qMax<qint64>(64LL * 1024LL,
                    static_cast<qint64>(queuedChanges.size() + candidates.size()) * 4096LL),
                  nullptr, &error))
            {
              committed.deferred = true;
              return committed;
            }
            if (!writeDatabase.transaction())
            {
              committed.error = writeDatabase.lastError().text();
              return committed;
            }
            bool transactionOpen = true;
            const auto rollback = qScopeGuard([&]() {
              if (transactionOpen)
              {
                writeDatabase.rollback();
              }
            });
            if (!dedup::DurableScanState::enqueueJournalChanges(
                  writeDatabase, sessionId, queuedChanges, &error, false))
            {
              committed.error = error;
              return committed;
            }

            // Membership is the append-only plan ledger, not an active
            // validation owner.  Only an active normal/spooled owner or an
            // exact active journal event is a conflict here; terminal rows
            // and ledger-only membership must still admit a fresh journal
            // event through the durable admission API below.
            QVector<dedup::JournalCandidateRecord> admissibleCandidates;
            QVector<QByteArray> admissibleEventKeys;
            admissibleCandidates.reserve(candidates.size());
            admissibleEventKeys.reserve(candidateEventKeys.size());
            for (qsizetype index = 0; index < candidates.size(); ++index)
            {
              auto& candidate = candidates[index];
              const QByteArray event = candidateEventKeys.at(index);
              QString replayError;
              const auto previous = dedup::DurableScanState::findJournalCandidateByEvent(
                writeDatabase, sessionId, identity, candidate.volumeKey, candidate.sourceUsn,
                candidate.operation, candidate.pathKey, &replayError);
              if (!replayError.isEmpty())
              {
                committed.error = replayError;
                return committed;
              }
              if (previous.has_value())
              {
                // The lookup key is not the complete immutable USN proof.
                // Never adopt persisted metadata for a different physical
                // file/parent or authorization locator just because its
                // source USN and canonical path collide.
                if (previous->volumeSerial != candidate.volumeSerial
                    || previous->fileId != candidate.fileId
                    || previous->parentVolumeSerial != candidate.parentVolumeSerial
                    || previous->parentFileId != candidate.parentFileId
                    || previous->scopeOrdinal != candidate.scopeOrdinal
                    || previous->pathKey != candidate.pathKey
                    || previous->relativePath != candidate.relativePath
                    || previous->mediaType != candidate.mediaType
                    || previous->attributes != candidate.attributes)
                {
                  continue;
                }
                if (previous->state == dedup::JournalCandidateState::Leased)
                {
                  // The foreground journal lane currently owns this event.
                  // Keep the page pending rather than advancing its witness
                  // as an unowned conflict; the next materializer attempt can
                  // observe the settled candidate and replay its descriptor.
                  committed.deferred = true;
                  return committed;
                }
                if (previous->state != dedup::JournalCandidateState::Pending)
                {
                  // Accepted/rejected rows are terminal historical owners.
                  // Leave this descriptor without an OwnedValidation record so
                  // the page remains explicitly unresolved instead of
                  // pretending that a new validation lease exists.
                  continue;
                }
                // Reopening a file can change incidental access timestamps.
                // Reuse the durable event snapshot for idempotent admission;
                // validation still reopens the current locator securely.
                candidate = *previous;
                candidate.admissionScanRunId = 0;
                candidate.operationId.clear();
              }

              const auto normalOwner = dedup::DurableScanState::hasActiveNormalJournalPathOwner(
                writeDatabase, sessionId, identity, candidate, &error);
              if (!normalOwner.has_value())
              {
                committed.error = error;
                return committed;
              }
              const bool ownedByNormalDiscovery = *normalOwner;
              if (ownedByNormalDiscovery)
              {
                continue;
              }
              admissibleCandidates.push_back(candidate);
              admissibleEventKeys.push_back(event);
            }
            candidates = std::move(admissibleCandidates);
            candidateEventKeys = std::move(admissibleEventKeys);

            dedup::JournalCandidateAdmissionResult admission;
            if (!dedup::DurableScanState::admitJournalCandidates(
                  writeDatabase, sessionId, identity, 0, operationId, candidates,
                  &admission, &error, false))
            {
              committed.deferred = true;
              return committed;
            }
            if (admission.admittedIds.size() != candidateEventKeys.size())
            {
              // A short admission receipt is not a valid page result.  Do
              // not let the missing IDs fall through as Conflict records and
              // advance the materialization cursor; the outer transaction
              // must roll back so the page can be retried safely.
              committed.error = QStringLiteral(
                "The journal candidate admission returned an incomplete ID set.");
              return committed;
            }
            QString descriptorError;
            const auto descriptors =
              dedup::DurableScanState::loadJournalChangeDescriptorsForPage(
                writeDatabase, expectedWitness, fromUsn, toUsn,
                dedup::kMaximumJournalPageRecords, true, &descriptorError);
            if (!descriptors.has_value())
            {
              committed.error = descriptorError;
              return committed;
            }
            QHash<QByteArray, qint64> candidateIdsByEvent;
            QHash<QByteArray, dedup::JournalMaterializationOperation> candidateOperationsByEvent;
            for (qsizetype index = 0; index < candidateEventKeys.size(); ++index)
            {
              candidateIdsByEvent.insert(
                candidateEventKeys.at(index), admission.admittedIds.at(index));
              candidateOperationsByEvent.insert(
                candidateEventKeys.at(index), candidates.at(index).operation);
            }
            QVector<qint64> queueIds;
            queueIds.reserve(descriptors->size());
            QVector<dedup::JournalMaterializationDispositionRecord> dispositions;
            dispositions.reserve(descriptors->size());
            for (const auto& descriptor : std::as_const(*descriptors))
            {
              queueIds.push_back(descriptor.id);
              const auto candidateId =
                candidateIdsByEvent.constFind(eventKey(descriptor.change));
              const QByteArray descriptorKey = eventKey(descriptor.change);
              const auto operation = candidateOperationsByEvent.contains(descriptorKey)
                ? candidateOperationsByEvent.value(descriptorKey)
                : (descriptor.change.changeKind == 0
                     ? dedup::JournalMaterializationOperation::Irrelevant
                     : (descriptor.change.changeKind == 3
                          ? dedup::JournalMaterializationOperation::Remove
                          : (descriptor.change.changeKind == 4
                               ? dedup::JournalMaterializationOperation::Rename
                               : (descriptor.change.oldPathKey.isEmpty()
                                    ? dedup::JournalMaterializationOperation::Add
                                    : dedup::JournalMaterializationOperation::Modify))));
              dedup::JournalMaterializationDispositionRecord record;
              record.queueId = descriptor.id;
              record.usn = descriptor.change.usn;
              record.pathKey = descriptor.change.newPathKey.isEmpty()
                ? descriptor.change.oldPathKey : descriptor.change.newPathKey;
              record.oldPathKey = descriptor.change.oldPathKey;
              record.newPathKey = descriptor.change.newPathKey;
              record.operation = operation;
              if (candidateId != candidateIdsByEvent.cend())
              {
                record.disposition =
                  dedup::JournalMaterializationDisposition::OwnedValidation;
                record.candidateKind =
                  dedup::JournalMaterializationCandidateKind::JournalCandidateLane;
                record.candidateId = candidateId.value();
              }
              else
              {
                // A previously queued event absent from today's native
                // resolution is not proof of irrelevance. It may be an
                // unresolved/replaced locator. Truly irrelevant raw events
                // never enter this queue; retain every unknown obligation.
                record.disposition = dedup::JournalMaterializationDisposition::Conflict;
                record.obligation = QStringLiteral(
                  "The journal event requires deferred validation or successor routing.");
              }
              dispositions.push_back(std::move(record));
            }
            QString pageError;
            const auto page = dedup::DurableScanState::recordJournalMaterializationPage(
              writeDatabase, expectedWitness, fromUsn, toUsn, queueIds, dispositions,
              &pageError, false);
            if (!page.has_value())
            {
              committed.error = pageError;
              return committed;
            }
            if (!writeDatabase.commit())
            {
              committed.error = writeDatabase.lastError().text();
              return committed;
            }
            transactionOpen = false;
            committed.witness = page->witness;
            QString sessionError;
            const auto session = dedup::DurableScanState::sessionById(
              writeDatabase, sessionId, &sessionError);
            if (!sessionError.isEmpty() || !session.has_value())
            {
              // The page is committed; the caller keeps its previous count
              // (qMax) when this read-back fails.
              qCWarning(dedup::diagnostics::scan).noquote()
                << QStringLiteral("Journal materializer committed-count read failed after commit: %1")
                     .arg(sessionError.isEmpty()
                            ? QStringLiteral("session row missing") : sessionError);
              return committed;
            }
            committed.discoveredCandidates = session->discoveredCandidates;
            return committed;
          },
          inputs.nativeOptions.stopToken,
          DbWriteCoordinator::RunningCancellationPolicy::WaitForCompletion).get();
      }
      catch (const DbWriteCoordinator::Cancelled&)
      {
        return result;
      }
      catch (const std::exception& error)
      {
        result.error = QString::fromUtf8(error.what());
        return result;
      }
      if (receipt.deferred)
      {
        deferredVolume = true;
        continue;
      }
      if (!receipt.error.isEmpty() || !receipt.witness.has_value())
      {
        result.error = receipt.error.isEmpty()
          ? QStringLiteral("The journal materializer did not receive a durable receipt.")
          : receipt.error;
        return result;
      }
      witness = *receipt.witness;
      result.discoveredCandidates = qMax(result.discoveredCandidates, receipt.discoveredCandidates);
      if (inputs.observeCommittedMembership)
      {
        inputs.observeCommittedMembership(receipt.discoveredCandidates);
      }
      ++committedPages;
    }
    if (attemptedPage)
    {
      roundRobinStart = (serviceStart + 1) % inputs.baselines.size();
    }
    if (!attemptedPage || allComplete)
    {
      break;
    }
  }

  bool complete = !deferredVolume;
  for (qsizetype index = 0; index < witnesses.size(); ++index)
  {
    const auto& witness = witnesses.at(index);
    if (!witness.has_value())
    {
      complete = complete && !volumeNeedsMaterialization.at(index);
      continue;
    }
    complete = complete
      && (witness->initialCursorUsn < 0
          || witness->materializedCursorUsn == witness->fixedFenceUsn);
  }
  result.complete = complete;
  result.deferred = !complete;
  return result;
}

}  // namespace scan_internal
