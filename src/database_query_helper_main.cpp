#include "DatabaseQueryHelperProtocol.h"
#include "DatabaseSchema.h"
#include "DatabaseStorageLocation.h"
#include "OperationHandleBudget.h"
#include "PathUtils.h"
#include "ScopeAuthorization.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QScopeGuard>
#include <QtCore/QTextStream>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <utility>

#ifdef Q_OS_WIN
#include <fcntl.h>
#include <io.h>
#endif

namespace {

using dedup::DatabaseQueryHelperEvent;
using dedup::DatabaseQueryHelperEventType;
using dedup::DatabaseQueryHelperOperation;

bool fileIdentityProofConflicts(const QByteArray& expected, const QByteArray& observed)
{
  if (expected.isEmpty())
    return false;
  if (expected.size() != 16)
    return true;

  // Run/sweep reservations use sixteen zero bytes as the
  // explicit "not bound yet" sentinel because the column requires a 16-byte
  // value.  The first securely authorized helper page binds the real identity
  // in the parent writer transaction.  Only a non-zero identity is a proof
  // that can conflict with a later mount or replacement.
  const QByteArray unboundIdentity(16, '\0');
  return expected != unboundIdentity && expected != observed;
}

bool writeEvent(const DatabaseQueryHelperEvent& event)
{
  auto encoded = dedup::encodeDatabaseQueryHelperEvent(event);
  if (!encoded)
    return false;
  encoded->append('\n');
  return std::fwrite(encoded->constData(), 1, static_cast<std::size_t>(encoded->size()), stdout)
           == static_cast<std::size_t>(encoded->size())
         && std::fflush(stdout) == 0;
}

enum class StdinLineStatus : std::uint8_t
{
  Line,
  EndOfFile,
  Error,
};

StdinLineStatus readBoundedStdinLine(QByteArray* out)
{
  out->clear();
  int ch = 0;
  while ((ch = std::fgetc(stdin)) != EOF)
  {
    if (ch == '\n')
      return StdinLineStatus::Line;
    if (out->size() >= dedup::kDatabaseQueryHelperMaxRequestBytes)
      return StdinLineStatus::Error;
    out->append(static_cast<char>(ch));
  }
  if (std::ferror(stdin) != 0)
    return StdinLineStatus::Error;
  return out->isEmpty() ? StdinLineStatus::EndOfFile : StdinLineStatus::Line;
}

std::expected<dedup::DatabaseQueryHelperRequest, QString> readBoundedRequestFrames()
{
  QByteArray firstLine;
  if (readBoundedStdinLine(&firstLine) != StdinLineStatus::Line)
    return std::unexpected(QStringLiteral("The query helper request is empty or oversized."));
  auto request = dedup::decodeDatabaseQueryHelperRequest(firstLine.trimmed());
  if (!request)
    return std::unexpected(request.error());
  const int expectedChunks = request->lexicalExcludedScopeChunks;
  if (expectedChunks > 0)
  {
    request->lexicalExcludedScopes.reserve(
      qMin(expectedChunks * dedup::kDatabaseQueryHelperMaxScopes,
           dedup::kDatabaseQueryHelperMaxLexicalExcludedScopes));
    for (int chunkIndex = 0; chunkIndex < expectedChunks; ++chunkIndex)
    {
      QByteArray chunkLine;
      if (readBoundedStdinLine(&chunkLine) != StdinLineStatus::Line)
        return std::unexpected(QStringLiteral("A skipped-folder continuation chunk is missing or oversized."));
      auto chunk = dedup::decodeDatabaseQueryHelperLexicalExcludedChunk(chunkLine.trimmed());
      if (!chunk)
        return std::unexpected(chunk.error());
      const bool expectFinal = (chunkIndex + 1 == expectedChunks);
      if (chunk->operationId != request->operationId || chunk->sequence != chunkIndex
          || chunk->finalChunk != expectFinal)
        return std::unexpected(QStringLiteral("A skipped-folder continuation chunk failed validation."));
      if (request->lexicalExcludedScopes.size() + chunk->scopes.size()
          > dedup::kDatabaseQueryHelperMaxLexicalExcludedScopes)
        return std::unexpected(QStringLiteral("The skipped-folder continuation exceeded its limit."));
      request->lexicalExcludedScopes += chunk->scopes;
    }
    request->lexicalExcludedScopeChunks = 0;
  }
  int extra = 0;
  while ((extra = std::fgetc(stdin)) != EOF)
  {
    if (extra != ' ' && extra != '\t' && extra != '\r' && extra != '\n')
      return std::unexpected(QStringLiteral("Unexpected trailing data after the query helper request."));
  }
  if (std::ferror(stdin) != 0)
    return std::unexpected(QStringLiteral("Failed while reading the query helper request."));
  return request;
}

QStringList precomputeLexicalExcludedPrefixes(const QStringList& scopes)
{
  QStringList prefixes;
  prefixes.reserve(scopes.size());
  for (const QString& scope : scopes)
  {
    const QString normalized = dedup::normalizeScopePrefixForCompare(scope);
    if (!normalized.isEmpty())
      prefixes.push_back(normalized);
  }
  if (prefixes.isEmpty())
    return prefixes;
  std::sort(prefixes.begin(), prefixes.end());
  QStringList minimal;
  minimal.reserve(prefixes.size());
  for (const QString& prefix : std::as_const(prefixes))
  {
    if (minimal.isEmpty() || !prefix.startsWith(minimal.constLast(), Qt::CaseSensitive))
      minimal.push_back(prefix);
  }
  return minimal;
}

bool isPathUnderLexicalExcludedPrefixes(
  const QStringList& sortedPrefixFreeExcluded, const QString& path)
{
  if (sortedPrefixFreeExcluded.isEmpty())
    return false;
  const QString child = dedup::normalizeScopePrefixForCompare(path);
  if (child.isEmpty())
    return false;
  const auto it = std::upper_bound(
    sortedPrefixFreeExcluded.cbegin(), sortedPrefixFreeExcluded.cend(), child);
  if (it == sortedPrefixFreeExcluded.cbegin())
    return false;
  return child.startsWith(*std::prev(it), Qt::CaseSensitive);
}

std::expected<void, QString> authorizeSource(
  const dedup::DatabaseQueryHelperRequest& request)
{
  const QFileInfo database(request.databasePath);
  if (!database.isAbsolute() || !database.exists() || !database.isFile() || database.isSymLink())
    return std::unexpected(QStringLiteral("The query helper source database is unavailable or aliased."));
  if (!request.sourceDatabaseIdentity.has_value() || !request.sourceParentIdentity.has_value())
    return std::unexpected(QStringLiteral("The query helper source authorization is incomplete."));
  if (!request.sourceDatabaseIdentity->valid() || request.sourceDatabaseIdentity->directory
      || !request.sourceParentIdentity->valid() || !request.sourceParentIdentity->directory)
    return std::unexpected(QStringLiteral("The query helper source authorization is invalid."));
  const QString path = database.absoluteFilePath();
  const QString parent = database.absolutePath();
  if (auto check = dedup::DatabaseStorageManifest::validatePhysicalIdentity(
        path, false, *request.sourceDatabaseIdentity);
      !check)
    return std::unexpected(QStringLiteral("The query helper source database identity changed: %1")
                             .arg(check.error()));
  if (auto check = dedup::DatabaseStorageManifest::validatePhysicalIdentity(
        parent, true, *request.sourceParentIdentity);
      !check)
    return std::unexpected(QStringLiteral("The query helper source parent identity changed: %1")
                             .arg(check.error()));
  return {};
}

bool writeProgress(const dedup::DatabaseQueryHelperOperation operation,
                   const QString& stage,
                   int* sequence)
{
  DatabaseQueryHelperEvent event;
  event.type = DatabaseQueryHelperEventType::Progress;
  event.operation = operation;
  event.sequence = (*sequence)++;
  event.stage = stage;
  return writeEvent(event);
}

bool writeCachePathProgress(const QString& scope,
                            const DatabaseManager::CacheValidationRow& row,
                            int* sequence, DatabaseQueryHelperOperation operation,
                            const QString& stage = {})
{
  DatabaseQueryHelperEvent event;
  event.type = DatabaseQueryHelperEventType::Progress;
  event.operation = operation;
  event.sequence = (*sequence)++;
  event.stage = stage.isEmpty() ? QStringLiteral("Checking duplicate file availability...") : stage;
  event.cacheScope = scope;
  event.cachePath = row.path;
  event.cachePathKey = row.pathKey;
  event.cacheRowId = row.rowId;
  event.cacheLastAttemptMs = row.lastAttemptMs;
  event.cacheLastSuccessfulMs = row.lastSuccessfulMs;
  event.cacheFirstIndexedMs = row.firstIndexedMs;
  return writeEvent(event);
}

bool writeCacheCleanupChunk(const DatabaseManager::CacheCleanupResult& cleanup, int* sequence,
                            DatabaseQueryHelperOperation operation)
{
  DatabaseQueryHelperEvent event;
  event.type = DatabaseQueryHelperEventType::Data;
  event.operation = operation;
  event.sequence = (*sequence)++;
  event.stage = QStringLiteral("Cache verification row complete");
  event.cacheCleanup = cleanup;
  event.cacheCleanup.groupVerification =
    operation == DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
  return writeEvent(event);
}

std::expected<DatabaseManager::CacheCleanupResult::ContentRecheckProof, QString>
recheckGroupContent(dedup::AuthorizedPath& opened,
                    const dedup::ScopeAuthorizationSnapshot& snapshot,
                    const dedup::DatabaseQueryHelperRequest& request,
                    const DatabaseManager::CacheValidationRow& row,
                    const dedup::OperationContext& context, QByteArray& buffer, int* sequence)
{
  const qsizetype headroom = dedup::authorizedPathRevalidationHeadroomReservation(opened, snapshot);
  auto reservation = snapshot.handleBudget()->tryAcquire(headroom);
  if (!reservation.acquired())
    return std::unexpected(QStringLiteral("Content recheck could not reserve verification handles. Retry Keep best."));
  const auto before = dedup::revalidateAuthorizedPathLocator(opened, snapshot, reservation.lease);
  if (!before || !dedup::sameContentSnapshot(*before, opened.openedIdentity()))
    return std::unexpected(QStringLiteral("The file changed before its content recheck. Retry Keep best."));
  if (!opened.rewindOpenedFile())
    return std::unexpected(QStringLiteral("The file could not be read for its content recheck. Retry Keep best."));
  if (buffer.isEmpty()) buffer = QByteArray(1024 * 1024, Qt::Uninitialized);
  QCryptographicHash hash(QCryptographicHash::Sha256);
  QElapsedTimer progress;
  progress.start();
  quint64 bytes = 0;
  if (!writeCachePathProgress(request.cacheScope, row, sequence, request.operation,
                             QStringLiteral("Rechecking file contents: 0 MB read")))
    return std::unexpected(QStringLiteral("The helper could not report content-recheck progress."));
  for (;;)
  {
    if (context.cancellationRequested())
      return std::unexpected(QStringLiteral("Content recheck was interrupted. Retry Keep best."));
    const auto count = opened.readOpenedFile(std::span<std::byte>(
      reinterpret_cast<std::byte*>(buffer.data()), static_cast<std::size_t>(buffer.size())));
    if (!count)
      return std::unexpected(QStringLiteral("The file could not be read completely. Retry Keep best when it is available."));
    if (*count == 0) break;
    hash.addData(QByteArrayView(buffer.constData(), static_cast<qsizetype>(*count)));
    bytes += *count;
    if (progress.elapsed() >= 250)
    {
      if (!writeCachePathProgress(request.cacheScope, row, sequence, request.operation,
           QStringLiteral("Rechecking file contents: %1 MB read").arg(bytes / (1024 * 1024))))
        return std::unexpected(QStringLiteral("The helper could not report content-recheck progress."));
      progress.restart();
    }
  }
  if (context.cancellationRequested())
    return std::unexpected(QStringLiteral("Content recheck was interrupted. Retry Keep best."));
  const auto after = opened.queryOpenedFileIdentity();
  const auto locator = dedup::revalidateAuthorizedPathLocator(opened, snapshot, reservation.lease);
  if (!after || !locator || !dedup::sameContentSnapshot(*before, *after)
      || !dedup::sameContentSnapshot(*before, *locator) || bytes != before->sizeBytes)
    return std::unexpected(QStringLiteral("The file changed during its content recheck. Retry Keep best."));
  DatabaseManager::CacheCleanupResult::ContentRecheckProof proof;
  proof.expected = row;
  proof.group = request.group;
  proof.digest = hash.result();
  proof.observed = *after;
  return proof;
}

template<typename T, typename Encoder>
bool writeChunks(const dedup::DatabaseQueryHelperOperation operation,
                 const QVector<T>& values,
                 int* sequence,
                 Encoder encoder)
{
  qsizetype position = 0;
  constexpr qsizetype maxChunk = 32;
  while (position < values.size())
  {
    qsizetype count = qMin<qsizetype>(maxChunk, values.size() - position);
    while (count > 0)
    {
      DatabaseQueryHelperEvent event;
      event.type = DatabaseQueryHelperEventType::Data;
      event.operation = operation;
      event.sequence = (*sequence)++;
      encoder(event, position, count, values);
      auto encoded = dedup::encodeDatabaseQueryHelperEvent(event);
      if (encoded)
      {
        encoded->append('\n');
        if (std::fwrite(encoded->constData(), 1, static_cast<std::size_t>(encoded->size()), stdout)
              == static_cast<std::size_t>(encoded->size())
            && std::fflush(stdout) == 0)
        {
          position += count;
          break;
        }
        return false;
      }
      --count;
    }
    if (count == 0)
      return false;
  }
  return true;
}

std::expected<DatabaseManager::CacheCleanupResult, QString> verifyCachePage(
  const dedup::DatabaseQueryHelperRequest& request,
  const dedup::OperationContext& context,
  int* sequence,
  DatabaseQueryHelperEvent* final)
{
  qint64 scopeDiscoveryElapsedMs = 0;
  const auto yieldCurrentPage = [&]() {
    DatabaseManager::CacheCleanupResult yielded;
    yielded.moreRemaining = true;
    yielded.resumeAfterPathKeyBlob = request.cacheCursorPathKey;
    yielded.resumeAfterRowId = request.cacheCursorRowId;
    yielded.resumeAfterLastAttemptMs = request.cacheCursorLastAttemptMs;
    yielded.resumeAfterLastSuccessfulMs = request.cacheCursorLastSuccessfulMs;
    yielded.resumeAfterFirstIndexedMs = request.cacheCursorFirstIndexedMs;
    return yielded;
  };
  const QByteArray expectedScopeKey =
    dedup::binaryPathKeyForDatabase(QStringView(request.cacheScope)).value_or(QByteArray{});
  if (expectedScopeKey.isEmpty() || expectedScopeKey != request.cacheScopePathKey)
    return std::unexpected(QStringLiteral("The cache-verification scope key does not match its locator."));
  if (!writeProgress(request.operation,
                     request.operation == DatabaseQueryHelperOperation::VerifyDuplicateGroupPage
                       ? QStringLiteral("Authorizing duplicate group location...")
                       : QStringLiteral("Authorizing scope %1").arg(request.cacheScope), sequence))
    return std::unexpected(QStringLiteral("The helper could not report scope authorization."));

  const QString connectionName =
    QStringLiteral("query_helper_cache_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  database.setDatabaseName(request.databasePath);
  database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
  const auto closeDatabase = qScopeGuard([&]() {
    if (database.isOpen())
      database.close();
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName);
  });
  if (!database.open())
    return std::unexpected(database.lastError().text());
  QString foreignKeyError;
  if (!dedup::enableAndVerifyForeignKeys(database, &foreignKeyError))
    return std::unexpected(foreignKeyError);

  // Skip scopes that contain none of this group's members before probing
  // their roots. An unrelated offline location must not block group marking.
  if (request.operation == DatabaseQueryHelperOperation::VerifyDuplicateGroupPage)
  {
    QString indexError;
    const QString groupIndex = dedup::activePublicationIndexName(
      database, QStringLiteral("idx_files_group_active"), &indexError);
    if (groupIndex.isEmpty()) return std::unexpected(indexError);
    QSqlQuery members(database);
    if (!members.prepare(QStringLiteral(
          "SELECT 1 FROM files INDEXED BY %1 "
          "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
          "WHERE typeof(files.hash)='blob' AND length(files.hash)=32 "
          "AND files.hash=? AND files.size_bytes=? AND files.media_type=? "
          "AND files.width=? AND files.height=? "
          "AND dir.dir_key>=? AND dir.dir_key<? LIMIT 1").arg(groupIndex)))
      return std::unexpected(members.lastError().text());
    const auto containsMembers = [&](const QString& scope) -> std::expected<bool, QString> {
      auto scopeKey = dedup::binaryPathKeyForDatabase(QStringView(scope));
      if (!scopeKey || scopeKey->isEmpty())
        return std::unexpected(QStringLiteral("A group discovery scope has an invalid path key."));
      QByteArray prefix = *scopeKey;
      if (prefix.right(2) != QByteArray("/\0", 2)) prefix.append(QByteArray("/\0", 2));
      QByteArray upper = prefix;
      for (qsizetype index = upper.size() - 1; index >= 0; --index)
      {
        const auto value = static_cast<unsigned char>(upper.at(index));
        if (value != 0xffU)
        { upper[index] = static_cast<char>(value + 1U); upper.truncate(index + 1); break; }
      }
      members.bindValue(0, QByteArray::fromHex(request.group.hashHex.toLatin1()));
      members.bindValue(1, request.group.sizeBytes);
      members.bindValue(2, static_cast<int>(request.group.mediaType));
      members.bindValue(3, request.group.width);
      members.bindValue(4, request.group.height);
      members.bindValue(5, prefix);
      members.bindValue(6, upper);
      if (!members.exec()) return std::unexpected(members.lastError().text());
      const bool found = members.next();
      if (members.lastError().isValid()) return std::unexpected(members.lastError().text());
      members.finish();
      return found;
    };
    if (request.discoverGroupScopes)
    {
      QElapsedTimer discoveryTimer;
      discoveryTimer.start();
      const qint64 discoveryBudgetMs = qMin<qint64>(100, request.cacheMaxElapsedMs);
      QStringList memberScopes;
      bool complete = true;
      for (const QString& scope : request.scopes)
      {
        if (context.cancellationToken
            && context.cancellationToken->load(std::memory_order_acquire))
        {
          auto cancelled = yieldCurrentPage();
          cancelled.cancelled = true;
          return cancelled;
        }
        // The scope count, indexed LIMIT 1 queries and existing process wall
        // deadline bound discovery. A partial list can never prove emptiness.
        if (discoveryTimer.elapsed() >= discoveryBudgetMs)
        { complete = false; break; }
        const auto found = containsMembers(scope);
        if (!found) return std::unexpected(found.error());
        if (*found) memberScopes.push_back(scope);
      }
      if (complete)
      {
        final->groupScopeDiscoveryComplete = true;
        final->groupMemberScopes = std::move(memberScopes);
      }
      scopeDiscoveryElapsedMs = discoveryTimer.elapsed();
      // Discovery consumes the existing page allowance rather than adding a
      // second 1.5-second phase ahead of the passive helper's wall deadline.
      // An individual SQLite call can overrun the cooperative cap; yield the
      // unchanged page cursor normally so the next helper can verify it.
      if (scopeDiscoveryElapsedMs >= request.cacheMaxElapsedMs)
        return yieldCurrentPage();
    }
    if (final->groupScopeDiscoveryComplete)
    {
      if (!final->groupMemberScopes.contains(request.cacheScope))
        return DatabaseManager::CacheCleanupResult{};
    }
    else
    {
      const auto found = containsMembers(request.cacheScope);
      if (!found) return std::unexpected(found.error());
      if (!*found) return DatabaseManager::CacheCleanupResult{};
    }
  }

  const auto handleBudget = std::make_shared<dedup::OperationHandleBudget>();
  dedup::ScopeAuthorizationOptions authorizationOptions;
  authorizationOptions.cancellationToken = context.cancellationToken;
  authorizationOptions.planTimeout = dedup::ScopeAuthorizationOptions::MaximumBackgroundPlanTimeout;
  const auto authorization = dedup::authorizePersistedScopes(
    std::move(authorizationOptions),
    QVector<dedup::PersistedScope>{
      dedup::PersistedScope{dedup::PersistedScopeKind::Included, request.cacheScope}},
    context.dataEpoch,
    handleBudget);

  DatabaseManager::CacheCleanupResult unavailable;
  unavailable.preserveUncertainRows = request.preserveUncertainRows;
  DatabaseManager::CacheCleanupResult::SweepSeed seed;
  seed.scopePathKey = request.cacheScopePathKey;
  seed.scopeLocator = request.cacheScope;
  std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> snapshot = authorization.snapshot;
  qsizetype authorizedIndex = -1;
  if (snapshot)
  {
    const QString expected = dedup::normalizePathForCompare(request.cacheScope);
    for (qsizetype index = 0;
         index < static_cast<qsizetype>(snapshot->authorizedScopes().size()); ++index)
    {
      if (dedup::normalizePathForCompare(snapshot->authorizedScopes().at(index).locator()) == expected)
      {
        authorizedIndex = index;
        const auto& identity = snapshot->authorizedScopes().at(index).identity();
        seed.rootVolumeSerial = identity.volumeSerial;
        seed.rootFileId = dedup::fileIdBytes(identity.fileId);
        seed.authorized = true;
        break;
      }
    }
  }
  if (authorizedIndex < 0)
  {
    for (const auto& quarantined : authorization.quarantinedScopes)
    {
      if (dedup::normalizePathForCompare(quarantined.locator)
          == dedup::normalizePathForCompare(request.cacheScope))
      {
        seed.lastError = quarantined.detail;
        break;
      }
    }
    if (seed.lastError.isEmpty())
      seed.lastError = QStringLiteral("The scope is offline or could not be authorized in time.");
    unavailable.sweepSeeds.push_back(std::move(seed));
    return unavailable;
  }


  // If this scope has a durable sweep identity, require the newly authorized
  // root to match it before any cached row can be classified as missing or
  // changed. A reconnected drive mounted at the same path is not the same
  // authority.
  const bool targeted = request.operation == DatabaseQueryHelperOperation::VerifyDuplicateGroupPage;
  const bool manualFull = request.cacheVerificationMode
                          == dedup::DatabaseQueryHelperCacheVerificationMode::ManualFull;
  QSqlQuery expectedRoot(database);
  if (!manualFull
      && expectedRoot.prepare(QStringLiteral(
        "SELECT root_volume_serial,root_file_id FROM cache_validation_sweeps "
        "WHERE scope_path_key=?")))
  {
    expectedRoot.bindValue(0, request.cacheScopePathKey);
    if (expectedRoot.exec() && expectedRoot.next())
    {
      const quint64 expectedVolume = dedup::unsignedIdentityValueFromSqlInteger(
        expectedRoot.value(0).toLongLong());
      const QByteArray expectedFileId = expectedRoot.value(1).toByteArray();
      if ((expectedVolume != 0 && expectedVolume != seed.rootVolumeSerial)
          || fileIdentityProofConflicts(expectedFileId, seed.rootFileId))
      {
        DatabaseManager::CacheCleanupResult replacedRoot;
        replacedRoot.preserveUncertainRows = request.preserveUncertainRows;
        seed.authorized = false;
        seed.lastError = QStringLiteral(
          "The configured root identity changed; cached rows were retained for explicit reconciliation.");
        replacedRoot.sweepSeeds.push_back(std::move(seed));
        return replacedRoot;
      }
    }
  }
  // A manual run binds its scope to the physical root identity captured when
  // the run was reserved.  The sweep table is only the identity source for
  // automatic maintenance; never resume a foreground run on a drive that
  // was remounted or substituted at the same path.
  if (request.cacheRunId > 0)
  {
    QSqlQuery expectedRunScope(database);
    if (!expectedRunScope.prepare(QStringLiteral(
          "SELECT root_volume_serial,root_file_id FROM cache_validation_run_scopes "
          "WHERE run_id=? AND scope_path_key=?")))
    {
      return std::unexpected(expectedRunScope.lastError().text());
    }
    expectedRunScope.bindValue(0, request.cacheRunId);
    expectedRunScope.bindValue(1, request.cacheScopePathKey);
    if (!expectedRunScope.exec())
      return std::unexpected(expectedRunScope.lastError().text());
    if (!expectedRunScope.next())
      return std::unexpected(QStringLiteral(
        "The manual verification scope reservation is missing or no longer compatible."));
    {
      const quint64 expectedVolume = dedup::unsignedIdentityValueFromSqlInteger(
        expectedRunScope.value(0).toLongLong());
      const QByteArray expectedFileId = expectedRunScope.value(1).toByteArray();
      if ((expectedVolume != 0 && expectedVolume != seed.rootVolumeSerial)
          || fileIdentityProofConflicts(expectedFileId, seed.rootFileId))
      {
        DatabaseManager::CacheCleanupResult replacedRunScope;
        seed.authorized = false;
        seed.lastError = QStringLiteral(
          "The manual verification scope identity changed; cached rows were retained.");
        replacedRunScope.sweepSeeds.push_back(std::move(seed));
        return replacedRunScope;
      }
    }
  }

  DatabaseManager::CacheCleanupOptions options;
  const int maximumRows = manualFull ? dedup::kDatabaseQueryHelperMaxCacheRows : 512;
  const qint64 maximumElapsed = manualFull ? qint64{2'000} : qint64{1'500};
  options.maxCheckedPaths = qBound(1, request.cacheMaxRows, maximumRows);
  options.maxElapsedMs = qMax<qint64>(
    qint64{1},
    qBound<qint64>(qint64{1}, request.cacheMaxElapsedMs, maximumElapsed) - scopeDiscoveryElapsedMs);
  options.resumeAfterPathKeyBlob = request.cacheCursorPathKey;
  options.resumeAfterRowId = request.cacheCursorRowId;
  options.resumeAfterLastAttemptMs = request.cacheCursorLastAttemptMs;
  options.resumeAfterLastSuccessfulMs = request.cacheCursorLastSuccessfulMs;
  options.resumeAfterFirstIndexedMs = request.cacheCursorFirstIndexedMs;
  // A ManualFull run owns a separate durable lane/cursor in
  // cache_validation_run_scopes.  An empty cursor is meaningful there: it
  // means that the current lane has just started (or that the previous lane
  // was exhausted).  Never import the low-priority sweep cursor in that case;
  // doing so can rewind a manual run to an unrelated automatic-cleanup
  // position and make already verified rows appear again on every lane
  // transition.  The sweep cursor remains the cursor source for
  // AutomaticSlice requests, which do not have a run-local cursor.
  if (!targeted && !manualFull && options.resumeAfterPathKeyBlob.isEmpty() && options.resumeAfterRowId == 0)
  {
    QSqlQuery sweepCursor(database);
    if (sweepCursor.prepare(QStringLiteral(
          "SELECT cursor_path_key,cursor_rowid FROM cache_validation_sweeps "
          "WHERE scope_path_key=? LIMIT 1")))
    {
      sweepCursor.bindValue(0, request.cacheScopePathKey);
      if (sweepCursor.exec() && sweepCursor.next())
      {
        options.resumeAfterPathKeyBlob = sweepCursor.value(0).toByteArray();
        options.resumeAfterRowId = qMax<qint64>(0, sweepCursor.value(1).toLongLong());
      }
    }
  }
  if (targeted) options.duplicateGroup = request.group;
  options.scopePathKeyPrefix = request.cacheScopePathKey;
  if (options.scopePathKeyPrefix.size() < 2
      || options.scopePathKeyPrefix.right(2) != QByteArray("/\0", 2))
  {
    options.scopePathKeyPrefix.append('/');
    options.scopePathKeyPrefix.append('\0');
  }
  options.deleteInvalidRows = false;
  options.deleteMissingRows = false;
  options.deleteChangedRows = false;
  options.prioritizeOldest = request.cachePreferOldest
    || request.cacheVerificationOrder
         == dedup::DatabaseQueryHelperCacheVerificationOrder::OldestFirst;
  options.orderingLane = static_cast<DatabaseManager::CacheValidationOrderingLane>(
    request.cacheOrderingLane == dedup::DatabaseQueryHelperCacheOrderingLane::Timestamped
      ? static_cast<int>(DatabaseManager::CacheValidationOrderingLane::Timestamped)
      : static_cast<int>(DatabaseManager::CacheValidationOrderingLane::Untracked));
  options.timestampLane = static_cast<DatabaseManager::CacheValidationTimestampLane>(
    request.cacheTimestampLane
      == dedup::DatabaseQueryHelperCacheTimestampLane::SuccessfullyVerified
      ? static_cast<int>(DatabaseManager::CacheValidationTimestampLane::SuccessfullyVerified)
      : static_cast<int>(DatabaseManager::CacheValidationTimestampLane::NeverSuccessfullyVerified));
  options.validationRunId = request.cacheRunId;
  options.targetGeneration = static_cast<qint64>(request.cacheTargetGeneration);
  for (const QString& excluded : request.excludedScopes)
  {
    const auto key = dedup::binaryPathKeyForDatabase(QStringView(excluded));
    if (key)
    {
      QByteArray prefix = *key;
      if (prefix.size() < 2 || prefix.right(2) != QByteArray("/\0", 2))
      {
        prefix.append('/');
        prefix.append('\0');
      }
      options.excludedScopePathKeyPrefixes.push_back(std::move(prefix));
    }
  }
  options.sweepSeeds.push_back(seed);
  // Oldest-first timestamp lanes are equality-bound to the currently
  // authorized physical volume so SQLite can use the leading volume column of
  // the validation-age indexes without a temporary sort. Unknown or stale
  // state-volume rows are handled by the canonical untracked lane; the union is
  // the same eligible set counted during reservation.
  options.volumeSerial = seed.rootVolumeSerial;

  const QStringList lexicalExcludedPrefixes =
    precomputeLexicalExcludedPrefixes(request.lexicalExcludedScopes);
  QByteArray contentBuffer;
  std::optional<DatabaseManager::CacheCleanupResult::ContentRecheckProof> contentProof;
  QString contentError;
  const auto probe = [snapshot, authorizedIndex, scope = request.cacheScope,
                       scopeKey = request.cacheScopePathKey, operation = request.operation, sequence,
                       &request, &context, &lexicalExcludedPrefixes, &contentBuffer, &contentProof,
                       &contentError, targeted](
                       const DatabaseManager::CacheValidationRow& row) {
    DatabaseManager::CacheValidationObservation observation;
    observation.scopeLocator = scope;
    observation.scopePathKey = scopeKey;
    const QString relativeText = QDir(scope).relativeFilePath(row.path);
    const std::filesystem::path relativePath = dedup::nativePath(relativeText);
    if (relativeText.isEmpty() || relativeText == QStringLiteral(".")
        || relativeText.startsWith(QStringLiteral("..")) || relativePath.has_root_name()
        || relativePath.has_root_directory() || relativePath.is_absolute())
    {
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Ambiguous;
      observation.detail = QStringLiteral("The cached path is outside the authorized scope.");
      return observation;
    }
    // A cached row under a skipped folder can get this far: the group check's
    // key ranges are exact-case, and cache cleanup sends no key range for
    // skipped folders. Refuse it by precomputed normalized prefix before it is
    // announced or opened, with its own Excluded reason so callers can delete
    // the cached row without reporting it as "went missing".
    if (isPathUnderLexicalExcludedPrefixes(lexicalExcludedPrefixes, row.path))
    {
      observation.state = dedup::LocalFileState::MissingOrNotRegularFile;
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Excluded;
      observation.detail = QStringLiteral("The cached path is under a skipped folder.");
      return observation;
    }
    if (!writeCachePathProgress(scope, row, sequence, operation))
    {
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Unavailable;
      observation.detail = QStringLiteral("The helper could not report the current filesystem path.");
      return observation;
    }
    const qsizetype handles = dedup::authorizedPathHandleReservation(relativePath);
    if (handles <= 0 || !snapshot->handleBudget())
    {
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Unavailable;
      observation.detail = QStringLiteral("No bounded handle reservation was available.");
      return observation;
    }
    auto reservation = snapshot->handleBudget()->tryAcquire(handles);
    if (!reservation.acquired())
    {
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Unavailable;
      observation.detail = QStringLiteral("No bounded handle reservation was available.");
      return observation;
    }
    auto opened = dedup::openAuthorizedPathForRead(
      *snapshot, authorizedIndex, relativePath, std::move(reservation.lease),
      dedup::FileContentLeaseMode::SharedRead);
    if (!opened)
    {
      const auto& error = opened.error();
      observation.detail = dedup::fileIdentityErrorDescription(error);
      if (operation == DatabaseQueryHelperOperation::VerifyDuplicateGroupPage
            ? dedup::isAuthoritativeMissingComponent(error)
            : error.code == dedup::FileIdentityErrorCode::PathNotFound)
      {
        observation.state = dedup::LocalFileState::MissingOrNotRegularFile;
        observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Missing;
      }
      else
      {
        observation.reason = error.code == dedup::FileIdentityErrorCode::UnauthorizedReparsePoint
                               ? DatabaseManager::CacheCleanupResult::FindingReason::Ambiguous
                               : DatabaseManager::CacheCleanupResult::FindingReason::Unavailable;
      }
      return observation;
    }
    const auto& identity = opened->openedIdentity();
    if ((identity.attributes & 0x10U) != 0U || dedup::isReparsePoint(identity.attributes)
        || identity.reparseTag != dedup::kNoReparseTag || identity.deletePending)
    {
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Ambiguous;
      observation.detail = QStringLiteral("The cached path is not a regular non-reparse file.");
      return observation;
    }
    dedup::FileId128 expectedId{};
    const bool identityMatches = dedup::fileIdFromBytes(row.physicalFileId, &expectedId)
                                 && identity.volumeSerial == row.volumeSerial
                                 && identity.fileId == expectedId;
    const bool attributesMatch = row.attributes == 0 || row.attributes == identity.attributes;
    observation.state = dedup::LocalFileState::RegularFile;
    observation.metadataMatches =
      identityMatches
      && identity.sizeBytes == static_cast<dedup::FileSize>(qMax<qint64>(0, row.sizeBytes))
      && identity.changeTime == row.changeTime100ns && identity.linkCount == row.linkCount
      && identity.reparseTag == row.reparseTag && attributesMatch;
    if (!observation.metadataMatches)
    {
      if (targeted || request.preserveUncertainRows)
      {
        if (!request.recheckChangedContent)
        {
          observation.state = dedup::LocalFileState::Unknown;
          observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Changed;
          observation.detail = QStringLiteral("File metadata changed; Keep best will recheck its contents before marking.");
          return observation;
        }
        auto proof = recheckGroupContent(*opened, *snapshot, request, row, context, contentBuffer, sequence);
        if (!proof)
        {
          contentError = proof.error();
          observation.state = dedup::LocalFileState::Unknown;
          observation.detail = contentError;
          return observation;
        }
        observation.metadataMatches =
          proof->observed.sizeBytes == static_cast<quint64>(qMax<qint64>(0, request.group.sizeBytes))
          && proof->digest == QByteArray::fromHex(request.group.hashHex.toLatin1());
        contentProof = std::move(*proof);
        if (observation.metadataMatches) return observation;
      }
      observation.reason = DatabaseManager::CacheCleanupResult::FindingReason::Changed;
      observation.detail = targeted ? QStringLiteral("The file contents no longer match this duplicate group.")
                                   : QStringLiteral("The cached physical identity or metadata changed.");
    }
    return observation;
  };

  // Publish each completed row as a bounded protocol chunk. If the helper is
  // terminated while a later native open is blocked, the parent can durably
  // apply every earlier outcome and advance only the outstanding row as an
  // unresolved finding. Keeping a complete page solely in helper memory would
  // either lose those outcomes or skip them when the process is killed.
  DatabaseManager::CacheCleanupResult seedChunk;
  seedChunk.preserveUncertainRows = request.preserveUncertainRows;
  seedChunk.moreRemaining = true;
  seedChunk.sweepSeeds.push_back(seed);
  if (!writeCacheCleanupChunk(seedChunk, sequence, request.operation))
    return std::unexpected(QStringLiteral("The helper could not publish scope authorization."));

  DatabaseManager::CacheCleanupResult terminal;
  terminal.groupVerification = targeted;
  terminal.preserveUncertainRows = request.preserveUncertainRows;
  terminal.validationRunId = request.cacheRunId;
  terminal.targetGeneration = static_cast<qint64>(request.cacheTargetGeneration);
  terminal.moreRemaining = true;

  // Fetch the bounded SQL page once inside verifyStaleCacheRowsFromDatabase
  // while still probing, root-revalidating, and streaming each completed row
  // immediately as its own Data frame so crash/timeout/cancel semantics stay
  // row-granular without issuing per-row SQL queries.
  const bool timestampedLane = options.prioritizeOldest
                               && options.orderingLane
                                    == DatabaseManager::CacheValidationOrderingLane::Timestamped;
  std::atomic_bool stopVerification{context.cancellationRequested()};
  QString fatalError;
  const auto streamingProbe = [&](const DatabaseManager::CacheValidationRow& row) {
    contentProof.reset();
    contentError.clear();
    const DatabaseManager::CacheValidationObservation observation = probe(row);
    if (context.cancellationRequested())
    {
      stopVerification.store(true, std::memory_order_release);
      return observation;
    }

    DatabaseManager::CacheCleanupResult rowResult;
    rowResult.groupVerification = targeted;
    rowResult.preserveUncertainRows = request.preserveUncertainRows;
    rowResult.validationRunId = options.validationRunId;
    rowResult.targetGeneration = options.targetGeneration;
    rowResult.checkedPaths = 1;
    rowResult.moreRemaining = true;
    rowResult.resumeAfterPathKey = row.path;
    rowResult.resumeAfterPathKeyBlob = row.pathKey;
    rowResult.resumeAfterRowId = row.rowId;
    if (timestampedLane)
    {
      rowResult.resumeAfterLastAttemptMs = row.lastAttemptMs;
      rowResult.resumeAfterLastSuccessfulMs = row.lastSuccessfulMs;
      rowResult.resumeAfterFirstIndexedMs = row.firstIndexedMs;
    }

    DatabaseManager::CacheCleanupResult::SweepProgress* sweepProgress = nullptr;
    if (!observation.scopePathKey.isEmpty() && !observation.scopeLocator.isEmpty())
    {
      DatabaseManager::CacheCleanupResult::SweepProgress progress;
      progress.scopePathKey = observation.scopePathKey;
      progress.scopeLocator = observation.scopeLocator;
      progress.cursorPathKey = row.pathKey;
      progress.cursorRowId = row.rowId;
      progress.checkedPaths = 1;
      progress.moreRemaining = true;
      progress.completed = false;
      rowResult.sweepProgress.push_back(std::move(progress));
      sweepProgress = &rowResult.sweepProgress.back();
    }

    if (observation.state == dedup::LocalFileState::MissingOrNotRegularFile)
    {
      if (observation.reason == DatabaseManager::CacheCleanupResult::FindingReason::Excluded)
        rowResult.excludedPathKeys.push_back(row.path);
      else
        rowResult.stalePathKeys.push_back(row.path);
      rowResult.affectedPathKeys.push_back(row.pathKey);
      if (sweepProgress != nullptr)
        sweepProgress->removedPaths += 1;
    }
    else if (observation.state == dedup::LocalFileState::RegularFile && observation.metadataMatches)
    {
      rowResult.verifiedPathKeys.push_back(row.path);
    }
    else if (observation.state == dedup::LocalFileState::RegularFile)
    {
      rowResult.changedPathKeys.push_back(row.path);
      rowResult.affectedPathKeys.push_back(row.pathKey);
      rowResult.changedPaths += 1;
      if (sweepProgress != nullptr)
        sweepProgress->changedPaths += 1;
    }
    else
    {
      DatabaseManager::CacheCleanupResult::Finding finding;
      finding.pathKey = row.pathKey;
      finding.path = row.path;
      finding.scopePathKey = observation.scopePathKey;
      finding.scopeLocator = observation.scopeLocator;
      finding.reason = observation.reason;
      finding.detail = observation.detail;
      rowResult.unresolvedFindings.push_back(std::move(finding));
      rowResult.unresolvedPaths += 1;
      if (sweepProgress != nullptr)
        sweepProgress->unresolvedPaths += 1;
    }

    if ((targeted || request.preserveUncertainRows)
        && (!contentError.isEmpty() || !rowResult.unresolvedFindings.isEmpty()))
    {
      if (request.recheckChangedContent)
      {
        fatalError = contentError.isEmpty()
          ? QStringLiteral("A duplicate file is unavailable or could not be verified. Retry Keep best when it is available.")
          : contentError;
        stopVerification.store(true, std::memory_order_release);
        return observation;
      }
      for (const auto& finding : std::as_const(rowResult.unresolvedFindings))
        rowResult.deferredPathKeys.push_back(finding.path);
      rowResult.deferredReason = !rowResult.unresolvedFindings.isEmpty()
          && rowResult.unresolvedFindings.first().reason
               == DatabaseManager::CacheCleanupResult::FindingReason::Changed
        ? QStringLiteral("File metadata changed; Keep best will recheck its contents before marking.")
        : QStringLiteral("A duplicate file is unavailable or could not be verified; cached entries were retained.");
      // Uncertainty must not become an active SQL exclusion while browsing.
      rowResult.unresolvedFindings.clear();
      rowResult.unresolvedPaths = 0;
      if (targeted)
        rowResult.sweepProgress.clear();
      else
        for (auto& progress : rowResult.sweepProgress)
          progress.unresolvedPaths = 0;
    }
    if (contentProof)
      rowResult.contentRechecks.push_back(std::move(*contentProof));

    // A result is not published until the exact authorized root still has the
    // identity that justified the filesystem classification.
    const qsizetype headroom = dedup::maximumScopeRevalidationHandleReservation(*snapshot);
    auto reservation = snapshot->handleBudget()->tryAcquire(headroom);
    bool rootStillValid = false;
    if (reservation.acquired())
    {
      rootStillValid = dedup::revalidateAuthorizedScopeLocator(
                         *snapshot, authorizedIndex, reservation.lease)
                         .has_value();
    }
    if (!rootStillValid)
    {
      fatalError = QStringLiteral(
        "The scope root changed or could not be revalidated after a verification row.");
      stopVerification.store(true, std::memory_order_release);
      return observation;
    }

    if (!writeCacheCleanupChunk(rowResult, sequence, request.operation))
    {
      fatalError = QStringLiteral("The helper could not publish a completed verification row.");
      stopVerification.store(true, std::memory_order_release);
      return observation;
    }

    terminal.resumeAfterPathKey = rowResult.resumeAfterPathKey;
    terminal.resumeAfterPathKeyBlob = rowResult.resumeAfterPathKeyBlob;
    terminal.resumeAfterRowId = rowResult.resumeAfterRowId;
    terminal.resumeAfterLastAttemptMs = rowResult.resumeAfterLastAttemptMs;
    terminal.resumeAfterLastSuccessfulMs = rowResult.resumeAfterLastSuccessfulMs;
    terminal.resumeAfterFirstIndexedMs = rowResult.resumeAfterFirstIndexedMs;
    return observation;
  };

  const auto pageResult = DatabaseManager::verifyStaleCacheRowsFromDatabase(
    database, &stopVerification, streamingProbe, {}, options);

  if (!fatalError.isEmpty())
    return std::unexpected(fatalError);

  if (pageResult.cancelled || context.cancellationRequested())
  {
    terminal.cancelled = true;
    // Cancellation is never proof that the current lane is exhausted.  Keep
    // the cursor at the last streamed row, if any, and force the caller to
    // retain the run as resumable even when no row was completed.
    terminal.moreRemaining = true;
    terminal.errorMessage = pageResult.errorMessage;
    return terminal;
  }

  if (!pageResult.errorMessage.isEmpty())
  {
    terminal.errorMessage = pageResult.errorMessage;
    return terminal;
  }

  // An authorized AutomaticSlice scope with no remaining eligible rows is
  // complete for this pass.  Emit a zero-delta completion marker so
  // mergeCacheCleanup flips completed=true and applyCacheValidationResultToDatabase
  // marks cache_validation_sweeps.state = Complete (2) and clears the cursor.
  terminal.moreRemaining = pageResult.moreRemaining;
  if (!targeted && !manualFull && !terminal.moreRemaining)
  {
    const QByteArray finalCursorKey = terminal.resumeAfterPathKeyBlob.isEmpty()
                                        ? options.resumeAfterPathKeyBlob
                                        : terminal.resumeAfterPathKeyBlob;
    const qint64 finalCursorRowId = terminal.resumeAfterRowId > 0
                                      ? terminal.resumeAfterRowId
                                      : options.resumeAfterRowId;
    terminal.sweepProgress.push_back(DatabaseManager::CacheCleanupResult::SweepProgress{
      request.cacheScopePathKey,
      request.cacheScope,
      finalCursorKey,
      finalCursorRowId,
      0,
      0,
      0,
      0,
      true,
      false,
      {}});
  }
  return terminal;
}

int runRequest(const dedup::DatabaseQueryHelperRequest& request)
{
  const auto authorized = authorizeSource(request);
  if (!authorized)
  {
    DatabaseQueryHelperEvent result;
    result.operation = request.operation;
    result.sequence = 0;
    result.stage = QStringLiteral("Authorizing database query");
    result.errorMessage = authorized.error();
    return writeEvent(result) ? 3 : 5;
  }

  int sequence = 0;
  if (!writeProgress(request.operation, QStringLiteral("Opening read-only database"), &sequence))
    return 5;
  dedup::OperationContext context;
  context.operationId = request.operationId;
  context.dataEpoch = request.dataEpoch;
  context.cancellationToken = std::make_shared<std::atomic_bool>(false);

  DatabaseQueryHelperEvent final;
  final.type = DatabaseQueryHelperEventType::Result;
  final.operation = request.operation;
  final.finalChunk = true;
  if (request.operation == DatabaseQueryHelperOperation::InspectStorage)
    final.storageDiagnostics.databasePath = request.databasePath;
  bool success = false;
  bool cancelled = false;
  QString errorMessage;

  if (request.operation == DatabaseQueryHelperOperation::LoadGroups)
  {
    DuplicateQueryService::GroupsRequest serviceRequest;
    serviceRequest.databasePath = request.databasePath;
    serviceRequest.mediaMode = request.mediaMode;
    serviceRequest.scopes = request.scopes;
    serviceRequest.excludedScopes = request.excludedScopes;
    serviceRequest.maxGroups = request.maxGroups;
    serviceRequest.offsetGroups = request.offsetGroups;
    serviceRequest.groupSort = request.groupSort;
    serviceRequest.minimumCopies = request.minimumCopies;
    serviceRequest.searchQuery = request.searchQuery;
    serviceRequest.includeTotalGroupCount = request.includeTotalGroupCount;
    serviceRequest.groupsSummaryPath = request.groupsSummaryPath;
    serviceRequest.groupsSummaryRevision = request.groupsSummaryRevision;
    serviceRequest.committedResultsGeneration = request.committedResultsGeneration;
    serviceRequest.groupsSummaryPatchBaseRevision = request.groupsSummaryPatchBaseRevision;
    serviceRequest.groupsSummaryPatchGroupKeys = request.groupsSummaryPatchGroupKeys;
    serviceRequest.context = context;
    const auto loaded = DuplicateQueryService::loadGroups(serviceRequest);
    final.groupsLoadPhaseTimings = loaded.groupsLoadPhaseTimings;
    if (loaded.cancelled)
      cancelled = true;
    else if (loaded.error.has_value())
      errorMessage = loaded.error->message;
    else
    {
      success = writeChunks(
        request.operation,
        loaded.groups,
        &sequence,
        [](DatabaseQueryHelperEvent& event, const qsizetype position, const qsizetype count,
           const QVector<dedup::DuplicateGroup>& values) {
          event.groups = values.mid(position, count);
        });
      if (!success)
        errorMessage = QStringLiteral("The query helper could not write group results.");
      final.totalGroupCount = loaded.totalGroupCount;
      final.matchingGroupCount = loaded.matchingGroupCount;
      final.totalGroupCountKnown = loaded.totalGroupCountKnown;
      final.overviewMetrics = loaded.overviewMetrics;
      final.manifestPath = loaded.groupsSummaryPath;
      final.groupsSummaryCacheHit = loaded.groupsSummaryCacheHit;
    }
  }
  else if (request.operation == DatabaseQueryHelperOperation::LoadFiles
           || request.operation == DatabaseQueryHelperOperation::LoadBulkFiles)
  {
    DuplicateQueryService::FilesRequest serviceRequest;
    serviceRequest.databasePath = request.databasePath;
    serviceRequest.group = request.group;
    serviceRequest.scopes = request.scopes;
    serviceRequest.excludedScopes = request.excludedScopes;
    serviceRequest.maxFiles = request.maxFiles;
    serviceRequest.context = context;
    const auto loaded = DuplicateQueryService::loadFiles(serviceRequest);
    if (loaded.cancelled)
      cancelled = true;
    else if (loaded.error.has_value())
      errorMessage = loaded.error->message;
    else if (loaded.files.size()
             > (request.operation == DatabaseQueryHelperOperation::LoadBulkFiles
                  ? dedup::kDatabaseQueryHelperMaxBulkProbeFiles
                  : dedup::kDatabaseQueryHelperMaxFiles))
    {
      // The database query is bounded by maxFiles, but keep the helper's
      // response boundary defensive if a resolver or an older database layer
      // ever violates that contract.  LoadBulkFiles may carry one overflow
      // sentinel; no other file operation may exceed the actionable limit.
      errorMessage = QStringLiteral(
        "The database query helper returned more files than its bounded response limit.");
    }
    else
    {
      success = writeChunks(
        request.operation,
        loaded.files,
        &sequence,
        [](DatabaseQueryHelperEvent& event, const qsizetype position, const qsizetype count,
           const QVector<dedup::DuplicateFile>& values) {
          event.files = values.mid(position, count);
        });
      if (!success)
        errorMessage = QStringLiteral("The query helper could not write file results.");
    }
  }
  else if (request.operation == DatabaseQueryHelperOperation::BuildLocationIndex)
  {
    DuplicateQueryService::LocationIndexRequest serviceRequest;
    serviceRequest.databasePath = request.databasePath;
    serviceRequest.group = request.group;
    serviceRequest.scopes = request.scopes;
    serviceRequest.excludedScopes = request.excludedScopes;
    serviceRequest.markedPaths = request.markedPaths;
    serviceRequest.context = context;
    const auto loaded = DuplicateQueryService::buildLocationIndex(serviceRequest);
    if (loaded.cancelled)
      cancelled = true;
    else if (loaded.error.has_value())
      errorMessage = loaded.error->message;
    else
    {
      success = writeChunks(
        request.operation,
        loaded.locations,
        &sequence,
        [](DatabaseQueryHelperEvent& event, const qsizetype position, const qsizetype count,
           const QVector<DuplicateQueryService::LocationSummary>& values) {
          event.locations = values.mid(position, count);
        });
      if (!success)
        errorMessage = QStringLiteral("The query helper could not write location results.");
      final.groupKey = loaded.groupKey;
      final.manifestPath = loaded.manifestPath;
      final.totalFileCount = loaded.totalFileCount;
      final.recommendedKeepPath = loaded.recommendedKeepPath;
    }
  }
  else if (request.operation == DatabaseQueryHelperOperation::InspectStorage)
  {
    final.storageDiagnostics = DatabaseManager::inspectStorageAtPath(
      request.databasePath, request.storageLargestObjectLimit, request.storageIncludeDetails,
      request.storageRetentionBeforeSessionId);
    errorMessage = final.storageDiagnostics.errorMessage;
    success = final.storageDiagnostics.available && errorMessage.isEmpty();
  }
  else if (request.operation == DatabaseQueryHelperOperation::LoadDirectoryIssuePage
           || request.operation == DatabaseQueryHelperOperation::CountDirectoryIssues
           || request.operation == DatabaseQueryHelperOperation::LoadDirectoryIssuePreview)
  {
    const QString connectionName =
      QStringLiteral("query_helper_directory_issue_%1")
        .arg(QUuid::createUuid().toString(QUuid::Id128));
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    database.setDatabaseName(request.databasePath);
    database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    const auto closeDatabase = qScopeGuard([&]() {
      if (database.isOpen())
        database.close();
      database = QSqlDatabase();
      QSqlDatabase::removeDatabase(connectionName);
    });
    if (!database.open())
    {
      errorMessage = database.lastError().text();
    }
    else if (!dedup::enableAndVerifyForeignKeys(database, &errorMessage))
    {
    }
    else
    {
      QSqlQuery busyTimeout(database);
      static_cast<void>(busyTimeout.exec(QStringLiteral("PRAGMA busy_timeout = 250")));
      QSqlQuery readOnly(database);
      static_cast<void>(readOnly.exec(QStringLiteral("PRAGMA query_only = ON")));
      if (request.operation == DatabaseQueryHelperOperation::LoadDirectoryIssuePage)
      {
        final.directoryIssuePage = DatabaseManager::loadDirectoryIssuePageFromDatabase(
          database, request.directoryIssuePage);
        errorMessage = final.directoryIssuePage.errorMessage;
      }
      else if (request.operation == DatabaseQueryHelperOperation::CountDirectoryIssues)
      {
        final.directoryIssueCounts = DatabaseManager::countDirectoryIssuesFromDatabase(
          database,
          request.directoryIssueSessionId,
          request.directoryIssueExcludedScopes,
          request.directoryIssueIncludeHistory);
        errorMessage = final.directoryIssueCounts.errorMessage;
      }
      else
      {
        QString previewError;
        const auto record = DatabaseManager::loadDirectoryIssueByIdFromDatabase(
          database, request.directoryIssueId, &previewError, request.directoryIssueExcludedScopes);
        if (!record)
        {
          final.directoryIssueFound = false;
          errorMessage = previewError;
        }
        else
        {
          final.directoryIssueFound = true;
          final.directoryIssueRecord = *record;
          final.directoryIssueDescendantCount =
            DatabaseManager::countActiveDirectoryIssueDescendantsFromDatabase(
              database, record->directoryLocator, request.directoryIssueSessionId,
              &previewError, request.directoryIssueExcludedScopes);
          errorMessage = previewError;
        }
      }
      if (errorMessage.isEmpty())
        success = true;
    }
  }
  else
  {
    auto verified = verifyCachePage(request, context, &sequence, &final);
    if (!verified)
    {
      errorMessage = verified.error();
    }
    else
    {
      final.cacheCleanup = std::move(*verified);
      cancelled = final.cacheCleanup.cancelled;
      errorMessage = final.cacheCleanup.errorMessage;
      success = !cancelled && errorMessage.isEmpty();
    }
  }

  if (auto after = authorizeSource(request); !after)
  {
    success = false;
    cancelled = false;
    errorMessage = after.error();
  }
  final.success = success && !cancelled && errorMessage.isEmpty();
  final.cancelled = cancelled;
  if (!final.success)
  {
    final.groupScopeDiscoveryComplete = false;
    final.groupMemberScopes.clear();
  }
  final.sequence = sequence++;
  final.errorMessage = errorMessage;
  final.stage = final.success ? QStringLiteral("Database query complete")
                              : (cancelled ? QStringLiteral("Database query cancelled")
                                            : QStringLiteral("Database query failed"));
  final.cacheCleanup.preserveUncertainRows = request.preserveUncertainRows;
  if (!writeEvent(final))
    return 5;
  return final.success ? 0 : (final.cancelled ? 4 : 3);
}

}  // namespace

int main(int argc, char* argv[])
{
  QCoreApplication application(argc, argv);
  if (application.arguments().size() != 2
      || application.arguments().at(1) != QStringLiteral("--stdio-single-operation"))
    return 2;
#ifdef Q_OS_WIN
  if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1)
    return 6;
#endif
  auto request = readBoundedRequestFrames();
  if (!request)
  {
    DatabaseQueryHelperEvent result;
    result.stage = QStringLiteral("Reading query helper request");
    result.errorMessage = request.error();
    return writeEvent(result) ? 2 : 5;
  }
  return runRequest(*request);
}
