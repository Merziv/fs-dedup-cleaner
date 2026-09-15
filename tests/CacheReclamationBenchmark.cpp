#include "DatabaseSchema.h"
#include "DurableScanState.h"

#include <QtCore/QCommandLineParser>
#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QIODevice>
#include <QtCore/QTextStream>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtSql/QSqlRecord>
#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>

#ifdef FS_DEDUP_CACHE_BENCHMARK_MAINTENANCE
#include "DbWriteCoordinator.h"
#include "Diagnostics.h"
#include "MaintenanceService.h"
#include <QtCore/QDateTime>
#include <QtCore/QLoggingCategory>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#endif
#endif

#ifndef FS_DEDUP_CACHE_BENCHMARK_BASELINE
#include "DatabaseManager.h"
#include "PathUtils.h"
#include "ScanTypes.h"
#include <QtCore/QFile>
#include <QtCore/QUrl>
#ifdef Q_OS_WIN
#include <QtCore/qt_windows.h>
#include <psapi.h>
#endif
#endif

#ifndef FS_DEDUP_CACHE_BENCHMARK_LABEL
#define FS_DEDUP_CACHE_BENCHMARK_LABEL "patched"
#endif

namespace {
constexpr int kRetiredSessions = 10;
constexpr int kCandidatesPerSession = 100'000;
constexpr int kDirectoriesPerSession = 6'000;
constexpr int kCurrentSession = kRetiredSessions + 1;
constexpr int kCanonicalFiles = 100'000;

void require(const bool accepted, const QString& detail)
{
  if (!accepted)
    throw std::runtime_error(detail.toStdString());
}

void emitReport(const QJsonObject& object)
{
  QTextStream output(stdout);
  output << QJsonDocument(object).toJson(QJsonDocument::Compact) << Qt::endl;
}

void execute(QSqlDatabase& database, const QString& sql)
{
  QSqlQuery query(database);
  require(query.exec(sql), query.lastError().text() + QStringLiteral("; SQL: ") + sql);
}

qint64 scalar(QSqlDatabase& database, const QString& sql)
{
  QSqlQuery query(database);
  require(query.exec(sql) && query.next(), query.lastError().text() + QStringLiteral("; SQL: ") + sql);
  return query.value(0).toLongLong();
}

QJsonObject footprint(QSqlDatabase& database)
{
  const qint64 pageSize = scalar(database, QStringLiteral("PRAGMA page_size"));
  return {
    {QStringLiteral("database_bytes"), QFileInfo(database.databaseName()).size()},
    {QStringLiteral("wal_bytes"), QFileInfo(database.databaseName() + QStringLiteral("-wal")).size()},
    {QStringLiteral("auto_vacuum"), scalar(database, QStringLiteral("PRAGMA auto_vacuum"))},
    {QStringLiteral("page_count"), scalar(database, QStringLiteral("PRAGMA page_count"))},
    {QStringLiteral("freelist_bytes"), scalar(database, QStringLiteral("PRAGMA freelist_count")) * pageSize}};
}

QByteArray queryDigest(QSqlDatabase& database, const QString& sql)
{
  QSqlQuery query(database);
  query.setForwardOnly(true);
  require(query.exec(sql), query.lastError().text());
  QCryptographicHash digest(QCryptographicHash::Sha256);
  const int columnCount = query.record().count();
  while (query.next())
  {
    QByteArray row;
    QDataStream stream(&row, QIODevice::WriteOnly);
    for (int column = 0; column < columnCount; ++column)
      stream << query.value(column);
    digest.addData(row);
  }
  require(!query.lastError().isValid(), query.lastError().text());
  return digest.result();
}

QByteArray preservedDigest(QSqlDatabase& database)
{
  QCryptographicHash digest(QCryptographicHash::Sha256);
  for (const QString& query : {
         QStringLiteral("SELECT * FROM files ORDER BY file_id"),
         QStringLiteral("SELECT * FROM scan_runs ORDER BY id"),
         QStringLiteral("SELECT * FROM scan_directory_issues ORDER BY id"),
         QStringLiteral("SELECT * FROM scan_discovery_sessions WHERE id=11"),
         QStringLiteral("SELECT * FROM scan_discovery_scopes WHERE session_id=11 ORDER BY scope_kind,ordinal"),
         QStringLiteral("SELECT * FROM scan_discovery_volumes WHERE session_id=11 ORDER BY volume_key"),
         QStringLiteral("SELECT * FROM scan_discovery_dirs WHERE session_id=11 ORDER BY id"),
         QStringLiteral("SELECT * FROM scan_discovery_files WHERE session_id=11 ORDER BY id"),
         QStringLiteral(
           "SELECT * FROM scan_discovery_file_spool WHERE session_id=11 "
           "ORDER BY directory_id,entry_kind,entry_key"),
         QStringLiteral("SELECT * FROM scan_discovery_membership_prefixes WHERE session_id=11 ORDER BY id"),
         QStringLiteral("SELECT * FROM scan_discovery_candidate_membership WHERE session_id=11 ORDER BY prefix_id,leaf_hash")})
    digest.addData(queryDigest(database, query));
  return digest.result();
}

void checkpoint(QSqlDatabase& database)
{
  QSqlQuery query(database);
  require(query.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")) && query.next(),
          query.lastError().text());
  require(query.value(0).toInt() == 0, QStringLiteral("Benchmark checkpoint unexpectedly has a reader."));
}

// Fixture names are ASCII and at most 16 characters (photo-100000.jpg).
// Build the application's exact LK-v1 UTF-16LE identity, not an ASCII blob.
QString compactAsciiLeafKeySql(const QString& leafExpression)
{
  QString sql = QStringLiteral("CAST(X'4c4b01'");
  for (int position = 1; position <= 16; ++position)
    sql += QStringLiteral(
      "||CASE WHEN length(%1)>=%2 THEN char(unicode(substr(%1,%2,1)),0) ELSE '' END")
      .arg(leafExpression).arg(position);
  return sql + QStringLiteral(" AS BLOB)");
}

void seed(QSqlDatabase& database, const int candidatesPerSession)
{
  QElapsedTimer timer;
  timer.start();
  QString error;
  require(dedup::ensureDatabaseSchema(database, &error), error);
  execute(database, QStringLiteral(
    "CREATE TEMP TABLE benchmark_sequence(n INTEGER PRIMARY KEY,photo_leaf_key BLOB,spool_leaf_key BLOB)"));
  execute(database, QStringLiteral(
    "WITH RECURSIVE seq(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM seq WHERE n<100000) "
    "INSERT INTO benchmark_sequence SELECT n,%1,%2 FROM seq")
    .arg(compactAsciiLeafKeySql(QStringLiteral("'photo-'||n||'.jpg'")),
         compactAsciiLeafKeySql(QStringLiteral("'spool-'||n||'.jpg'"))));
  execute(database, QStringLiteral("BEGIN IMMEDIATE"));
  for (int session = 1; session <= kCurrentSession; ++session)
  {
    const int directoryCount = session == kCurrentSession ? 60 : kDirectoriesPerSession;
    const int candidateCount = session == kCurrentSession ? 1'000 : candidatesPerSession;
    const int offset = (session - 1) * kDirectoriesPerSession;
    execute(database, QStringLiteral(
      "INSERT INTO scan_discovery_sessions(id,configuration_digest,generation,state,coverage_state,"
      "media_mode,authorization_epoch,created_ms,updated_ms,discovered_candidates,"
      "candidate_plan_state,candidate_count_valid,unique_checked_count,unique_checked_count_valid) "
      "VALUES(%1,zeroblob(32),1,%2,0,0,1,100,100,%3,0,1,0,1)")
      .arg(session).arg(session == kCurrentSession ? 4 : 6).arg(candidateCount));
    execute(database, QStringLiteral(
      "INSERT INTO scan_discovery_scopes(session_id,scope_kind,ordinal,locator,path_key,"
      "root_volume_serial,root_file_id,volume_key,enabled) "
      "VALUES(%1,0,0,'C:/cache-reclamation-benchmark',X'2222',zeroblob(8),zeroblob(16),X'2222',1)")
      .arg(session));
    execute(database, QStringLiteral(
      "INSERT INTO scan_discovery_volumes(session_id,volume_key,volume_serial,journal_supported,state) "
      "VALUES(%1,X'2222',zeroblob(8),0,0)").arg(session));
    execute(database, QStringLiteral(
      "INSERT INTO scan_discovery_dirs(id,session_id,scope_ordinal,generation,relative_path,"
      "relative_path_key,volume_key,directory_file_id,parent_directory_id,state) "
      "SELECT %1+n,%2,0,1,'directory-'||n,CAST('directory-'||n AS BLOB),"
      "X'2222',CAST(substr('0000000000000000'||n,-16) AS BLOB),"
      "CASE WHEN n % 100=1 THEN NULL ELSE %1+((n-1)/100)*100+1 END,2 "
      "FROM benchmark_sequence WHERE n<=%3").arg(offset).arg(session).arg(directoryCount));
    execute(database, QStringLiteral(
      "INSERT INTO scan_discovery_files(id,session_id,directory_id,leaf_name,leaf_key,volume_serial,"
      "file_id,media_type,size_bytes,state,created_ms,updated_ms) "
      "SELECT (%1-1)*100000+n,%1,%2+((n-1) % %3)+1,'photo-'||n||'.jpg',"
      "photo_leaf_key,zeroblob(8),CAST(substr('0000000000000000'||n,-16) AS BLOB),"
      "1,4096,CASE WHEN %1=11 THEN 0 ELSE CASE n % 3 WHEN 0 THEN 0 WHEN 1 THEN 2 ELSE 3 END END,100,100 "
      "FROM benchmark_sequence WHERE n<=%4")
      .arg(session).arg(offset).arg(directoryCount).arg(candidateCount));
    execute(database, QStringLiteral(
      "INSERT INTO scan_discovery_file_spool(session_id,directory_id,entry_kind,entry_key,leaf_name,"
      "volume_serial,file_id,parent_volume_serial,parent_file_id,media_type,size_bytes,created_ms,updated_ms) "
      "SELECT %1,%2+((n-1) % %3)+1,0,spool_leaf_key,'spool-'||n||'.jpg',"
      "zeroblob(8),CAST(substr('0000000000000000'||n,-16) AS BLOB),"
      "zeroblob(8),zeroblob(16),1,4096,100,100 FROM benchmark_sequence WHERE n<=%4")
      .arg(session).arg(offset).arg(directoryCount).arg(session == kCurrentSession ? 0 : candidateCount));
    execute(database, QStringLiteral(
      "INSERT INTO scan_discovery_membership_prefixes(id,session_id,dir_key) "
      "SELECT %1+n,%2,'WL1:1:C:/cache-reclamation-benchmark/directory-'||n "
      "FROM benchmark_sequence WHERE n<=%3")
      .arg(offset).arg(session).arg(directoryCount));
    execute(database, QStringLiteral(
      "INSERT INTO scan_discovery_candidate_membership(session_id,prefix_id,leaf_hash,plan_generation) "
      "SELECT %1,%2+((n-1) % %3)+1,CAST(substr('0000000000000000'||n,-16) AS BLOB),1 "
      "FROM benchmark_sequence WHERE n<=%4")
      .arg(session).arg(offset).arg(directoryCount).arg(candidateCount));
    if (session != kCurrentSession)
      execute(database, QStringLiteral(
        "INSERT INTO scan_discovery_gc_cursor(session_id,phase,table_name,cursor_kind,"
        "last_numeric_key,last_blob_key,updated_ms) "
        "VALUES(%1,0,'scan_directory_completion_queue',0,0,X'',100)").arg(session));
    else
      execute(database, QStringLiteral(
        "UPDATE scan_discovery_dirs SET pending_file_jobs=(SELECT count(*) FROM scan_discovery_files f "
        "WHERE f.directory_id=scan_discovery_dirs.id AND f.state=0) WHERE session_id=11"));
    execute(database, QStringLiteral("COMMIT"));
    checkpoint(database);
    emitReport({{QStringLiteral("event"), QStringLiteral("seed_session")},
                {QStringLiteral("session"), session},
                {QStringLiteral("elapsed_ms"), timer.elapsed()},
                {QStringLiteral("footprint"), footprint(database)}});
    execute(database, QStringLiteral("BEGIN IMMEDIATE"));
  }
  // Canonical rows must reference a completed run. Otherwise normal writer
  // initialization legitimately recovers them from missing run zero before
  // the maintenance workload begins, invalidating the preservation baseline.
  execute(database, QStringLiteral(
    "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode) VALUES(1,0,1,0)"));
#ifndef FS_DEDUP_CACHE_BENCHMARK_BASELINE
  const auto canonicalSplit =
    dedup::splitCanonicalFilePath(u"C:/cache-reclamation-benchmark/canonical-00000001.jpg");
  require(canonicalSplit.has_value(), QStringLiteral("Benchmark canonical directory split failed."));
  qint64 canonicalDirId = 0;
  require(
    dedup::ensureFileDirectoryId(
      database, canonicalSplit->dirPath, canonicalSplit->dirKey, &canonicalDirId, &error),
    error);
  execute(
    database,
    QStringLiteral(
      "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run,discovery_session_id) "
      "SELECT %1,printf('canonical-%08d.jpg',n),CAST(printf('%032d',(n-1)/4) AS BLOB),4096,1,1,11 "
      "FROM benchmark_sequence")
      .arg(canonicalDirId));
#else
  execute(database, QStringLiteral(
    "INSERT INTO files(path,path_key,hash,size_bytes,media_type,last_seen_run,discovery_session_id) "
    "SELECT printf('C:/cache-reclamation-benchmark/canonical-%08d.jpg',n),"
    "CAST(printf('canonical-%08d',n) AS BLOB),CAST(printf('%032d',(n-1)/4) AS BLOB),4096,1,1,11 "
    "FROM benchmark_sequence"));
#endif
  execute(database, QStringLiteral("COMMIT"));
  checkpoint(database);
  require(scalar(database, QStringLiteral("SELECT count(*) FROM files")) == kCanonicalFiles,
          QStringLiteral("Incorrect canonical fixture count."));
  require(scalar(database, QStringLiteral("SELECT count(*) FROM scan_discovery_files WHERE session_id<>11"))
            == kRetiredSessions * candidatesPerSession,
          QStringLiteral("Incorrect retired candidate fixture count."));
  require(scalar(database, QStringLiteral("SELECT count(*) FROM scan_discovery_dirs WHERE session_id<>11"))
            == kRetiredSessions * kDirectoriesPerSession,
          QStringLiteral("Incorrect retired directory fixture count."));
  require(scalar(database, QStringLiteral("SELECT count(*) FROM scan_discovery_files WHERE session_id=11 AND state=0")) == 1'000
            && scalar(database, QStringLiteral("SELECT sum(pending_file_jobs) FROM scan_discovery_dirs WHERE session_id=11")) == 1'000,
          QStringLiteral("Current resumable fixture candidates do not match directory counters."));
  emitReport({{QStringLiteral("event"), QStringLiteral("seed_complete")},
              {QStringLiteral("elapsed_ms"), timer.elapsed()},
              {QStringLiteral("files_per_retired_session"), candidatesPerSession},
              {QStringLiteral("retired_candidates"), kRetiredSessions * candidatesPerSession},
              {QStringLiteral("retired_directories"), kRetiredSessions * kDirectoriesPerSession},
              {QStringLiteral("current_session"), kCurrentSession},
              {QStringLiteral("canonical_files"), kCanonicalFiles},
              {QStringLiteral("preserved_sha256"), QString::fromLatin1(preservedDigest(database).toHex())},
              {QStringLiteral("footprint"), footprint(database)}});
}

QJsonArray queryPlan(QSqlDatabase& database, const QString& sql, const QStringList& values = {})
{
  QSqlQuery query(database);
  require(query.prepare(QStringLiteral("EXPLAIN QUERY PLAN ") + sql), query.lastError().text());
  for (const QString& value : values)
    query.addBindValue(value);
  require(query.exec(), query.lastError().text());
  QJsonArray result;
  while (query.next())
    result.append(query.value(3).toString());
  return result;
}

double percentile(QVector<double> values, const double quantile)
{
  if (values.isEmpty())
    return 0.0;
  std::sort(values.begin(), values.end());
  const auto index = static_cast<qsizetype>(std::ceil(quantile * static_cast<double>(values.size()))) - 1;
  return values[std::clamp<qsizetype>(index, 0, values.size() - 1)];
}

#ifdef FS_DEDUP_CACHE_BENCHMARK_MAINTENANCE
std::atomic<qint64> routineCleanupLogRecords{0};
QtMessageHandler benchmarkLogHandler = nullptr;

void countMaintenanceMessages(QtMsgType type, const QMessageLogContext& context,
                              const QString& message)
{
  if (type == QtInfoMsg && (message.startsWith(QStringLiteral("storage_cleanup_boundary"))
                           || message.startsWith(QStringLiteral("storage_cleanup_slice"))))
    routineCleanupLogRecords.fetch_add(1, std::memory_order_relaxed);
  if (benchmarkLogHandler != nullptr)
    benchmarkLogHandler(type, context, message);
}

struct ProcessIo
{
  bool available = false;
  qint64 readBytes = 0;
  qint64 writeBytes = 0;
};

ProcessIo processIo()
{
#ifdef Q_OS_WIN
  IO_COUNTERS counters{};
  if (GetProcessIoCounters(GetCurrentProcess(), &counters))
    return {true, static_cast<qint64>(counters.ReadTransferCount),
            static_cast<qint64>(counters.WriteTransferCount)};
#endif
  return {};
}

void maintenance(QSqlDatabase& database, const int maximumSlices, const int maximumSeconds,
                 const bool requireComplete)
{
  require(scalar(database, QStringLiteral("SELECT count(*) FROM scan_discovery_sessions WHERE id=11")) == 1,
          QStringLiteral("The database is not a benchmark fixture."));
  const QString path = database.databaseName();
  const auto before = footprint(database);
  const QByteArray protectedBefore = preservedDigest(database);
  auto writer = std::make_shared<DbWriteCoordinator>(path);
  require(writer->ready(), writer->initializationError());
  require(protectedBefore == preservedDigest(database),
          QStringLiteral("Benchmark fixture changed during writer initialization."));
  // Keep production Info logging, including its normal synchronous flushing.
  // Debug transaction detail is deliberately disabled for both compared builds.
  QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false"));
  dedup::diagnostics::Options logOptions;
  logOptions.directory = path + QStringLiteral(".logs");
  QString error;
  require(dedup::diagnostics::initialize(logOptions, &error), error);
  routineCleanupLogRecords.store(0, std::memory_order_relaxed);
  benchmarkLogHandler = qInstallMessageHandler(countMaintenanceMessages);

  QVector<double> writerLatencies;
  QString probeError;
  std::mutex samplesMutex;
  std::atomic<qint64> peakWalBytes{0};
  std::jthread probe([&](std::stop_token stop) {
    while (!stop.stop_requested())
    {
      QElapsedTimer latency;
      latency.start();
      try
      {
        const QString failure = writer->execute([](QSqlDatabase& connection) {
          QSqlQuery query(connection);
          if (!query.exec(QStringLiteral("BEGIN IMMEDIATE")))
            return query.lastError().text();
          if (!query.exec(QStringLiteral("ROLLBACK")))
            return query.lastError().text();
          return QString{};
        });
        const double elapsedMs = static_cast<double>(latency.nsecsElapsed()) / 1'000'000.0;
        {
          std::lock_guard lock(samplesMutex);
          writerLatencies.append(elapsedMs);
          if (!failure.isEmpty())
            probeError = failure;
        }
        const qint64 bytes = qMax<qint64>(0, QFileInfo(path + QStringLiteral("-wal")).size());
        peakWalBytes.store(qMax(peakWalBytes.load(), bytes));
      }
      catch (const std::exception& failure)
      {
        std::lock_guard lock(samplesMutex);
        probeError = QString::fromUtf8(failure.what());
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });
  dedup::MaintenanceService::StorageOptimizationRequest request;
  request.databasePath = path;
  request.writeCoordinator = writer;
  request.dedicated = false;
  request.allowCompaction = false;
  // Mirrors MaintenanceService's non-dedicated idle storage slice.
  request.maximumElapsedMs = 400;
  request.sessionGcRows = dedup::kMaximumSupersededSessionGcRows;
  request.context.operationId = QStringLiteral("maintenance-benchmark");
  qint64 rows = 0;
  qint64 vacuumCalls = 0;
  qint64 vacuumBytes = 0;
  int slices = 0;
  bool more = true;
  bool deferred = false;
  QString maintenanceError;
  const ProcessIo ioBefore = processIo();
  QElapsedTimer elapsed;
  elapsed.start();
  qint64 lastReport = 0;
  while (more && slices < maximumSlices
         && elapsed.elapsed() < static_cast<qint64>(maximumSeconds) * 1'000)
  {
    const auto result = dedup::MaintenanceService::optimizeStorage(request);
    ++slices;
    rows += result.sessionGc.rowsRemoved;
    vacuumCalls += result.vacuum.attempted ? 1 : 0;
    vacuumBytes += result.vacuum.reclaimedBytes;
    request.continuation = result.continuation;
    more = result.moreRemaining;
    deferred = result.deferred;
    maintenanceError = result.errorMessage;
    if (!result.success || result.deferred || result.cancelled)
      break;
    if (elapsed.elapsed() - lastReport >= 1'000)
    {
      lastReport = elapsed.elapsed();
      emitReport({{QStringLiteral("event"), QStringLiteral("maintenance_progress")},
                  {QStringLiteral("slices"), slices},
                  {QStringLiteral("rows_removed"), rows},
                  {QStringLiteral("elapsed_ms"), elapsed.elapsed()},
                  {QStringLiteral("vacuum_calls"), vacuumCalls}});
    }
    // Match the application's automatic storage continuation interval.
    if (more)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  const qint64 totalMs = elapsed.elapsed();
  probe.request_stop();
  probe.join();
  const ProcessIo ioAfter = processIo();
  qInstallMessageHandler(benchmarkLogHandler);
  benchmarkLogHandler = nullptr;
  dedup::diagnostics::shutdown();
  writer->requestStop();
  const bool writerClosed = writer->close(std::chrono::seconds(2));
  const bool preserved = protectedBefore == preservedDigest(database);
  const auto after = footprint(database);
  qint64 logBytes = 0;
  const QDir logDirectory(logOptions.directory);
  for (const auto& log : logDirectory.entryInfoList(QDir::Files))
    logBytes += log.size();
  const qint64 readBytes = ioAfter.readBytes - ioBefore.readBytes;
  const qint64 writeBytes = ioAfter.writeBytes - ioBefore.writeBytes;
  emitReport({{QStringLiteral("event"), QStringLiteral("maintenance_complete")},
              {QStringLiteral("label"), QStringLiteral(FS_DEDUP_CACHE_BENCHMARK_LABEL)},
              {QStringLiteral("slices"), slices},
              {QStringLiteral("rows_removed"), rows},
              {QStringLiteral("elapsed_ms"), totalMs},
              {QStringLiteral("rows_per_second"), static_cast<double>(rows) * 1'000.0 / std::max<qint64>(1, totalMs)},
              {QStringLiteral("writer_probe_samples"), writerLatencies.size()},
              {QStringLiteral("writer_median_ms"), percentile(writerLatencies, 0.5)},
              {QStringLiteral("writer_p95_ms"), percentile(writerLatencies, 0.95)},
              {QStringLiteral("writer_max_ms"), percentile(writerLatencies, 1.0)},
              {QStringLiteral("process_io_available"), ioBefore.available && ioAfter.available},
              {QStringLiteral("process_read_bytes"), readBytes},
              {QStringLiteral("process_write_bytes"), writeBytes},
              {QStringLiteral("process_io_bytes_per_row"), static_cast<double>(readBytes + writeBytes) / std::max<qint64>(1, rows)},
              {QStringLiteral("routine_cleanup_log_records"), routineCleanupLogRecords.load()},
              {QStringLiteral("retained_log_bytes"), logBytes},
              {QStringLiteral("peak_observed_wal_bytes"), peakWalBytes.load()},
              {QStringLiteral("vacuum_calls"), vacuumCalls},
              {QStringLiteral("vacuum_reclaimed_bytes"), vacuumBytes},
              {QStringLiteral("more_remaining"), more},
              {QStringLiteral("deferred"), deferred},
              {QStringLiteral("error"), maintenanceError},
              {QStringLiteral("preserved"), preserved},
              {QStringLiteral("preserved_sha256"), QString::fromLatin1(protectedBefore.toHex())},
              {QStringLiteral("before"), before},
              {QStringLiteral("after"), after}});
  require(probeError.isEmpty(), probeError);
  require(writerClosed, QStringLiteral("Benchmark writer did not close."));
  require(preserved, QStringLiteral("Canonical/current/recovery rows changed during maintenance."));
  require(maintenanceError.isEmpty() && !deferred,
          QStringLiteral("Fixture maintenance unexpectedly deferred: ") + maintenanceError);
  require(!requireComplete || !more, QStringLiteral("Maintenance drain exceeded its bounded allowance."));
}
#endif

void foreground(QSqlDatabase& database, const int rounds)
{
#ifndef FS_DEDUP_CACHE_BENCHMARK_BASELINE
  const QList<QPair<QString, QString>> cases{
    {QStringLiteral("duplicate_groups"), QStringLiteral(
      "SELECT files.hash,files.size_bytes,files.media_type,files.width,files.height,count(*) "
      "FROM files CROSS JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
      "WHERE files.media_type=1 AND typeof(files.hash)='blob' AND length(files.hash)=32 "
      "AND files.dir_id>0 AND files.leaf_name<>'' AND dir.dir_path<>'' AND length(dir.dir_key)>0 "
      "GROUP BY files.hash,files.size_bytes,files.media_type,files.width,files.height HAVING count(*)>1 LIMIT 100")},
    {QStringLiteral("duplicate_files"), QStringLiteral(
      "SELECT dir.dir_path||files.leaf_name,files.size_bytes FROM files "
      "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
      "WHERE files.hash=CAST(printf('%032d',1) AS BLOB) "
      "AND files.size_bytes=4096 AND files.media_type=1 ORDER BY dir.dir_path||files.leaf_name LIMIT 256")},
    {QStringLiteral("cache_reuse_lookup"), QStringLiteral(
      "SELECT dir.dir_path||files.leaf_name,files.hash,files.size_bytes FROM files "
      "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
      "WHERE dir.dir_key=(SELECT dir_key FROM file_directories LIMIT 1) "
      "AND files.leaf_name='canonical-00050000.jpg'")},
    {QStringLiteral("current_candidate_page"), QStringLiteral(
      "SELECT id FROM scan_discovery_files WHERE session_id=11 AND state=0 ORDER BY id LIMIT 256")}};
#else
  const QList<QPair<QString, QString>> cases{
    {QStringLiteral("duplicate_groups"), QStringLiteral(
      "SELECT hash,size_bytes,media_type,width,height,count(*) FROM files "
      "WHERE media_type=1 AND typeof(hash)='blob' AND length(hash)=32 "
      "AND path<>'' AND length(path_key)>0 "
      "GROUP BY hash,size_bytes,media_type,width,height HAVING count(*)>1 LIMIT 100")},
    {QStringLiteral("duplicate_files"), QStringLiteral(
      "SELECT path,size_bytes FROM files WHERE hash=CAST(printf('%032d',1) AS BLOB) "
      "AND size_bytes=4096 AND media_type=1 ORDER BY path LIMIT 256")},
    {QStringLiteral("cache_reuse_lookup"), QStringLiteral(
      "SELECT path,hash,size_bytes FROM files WHERE path_key=CAST('canonical-00050000' AS BLOB)")},
    {QStringLiteral("current_candidate_page"), QStringLiteral(
      "SELECT id FROM scan_discovery_files WHERE session_id=11 AND state=0 ORDER BY id LIMIT 256")}};
#endif
  for (const auto& test : cases)
  {
    QVector<double> warm;
    QVector<double> resetCache;
    for (int index = 0; index < rounds * 2; ++index)
    {
      if (index % 2 == 0)
        execute(database, QStringLiteral("PRAGMA shrink_memory"));
      QElapsedTimer timer;
      timer.start();
      QSqlQuery query(database);
      require(query.exec(test.second), query.lastError().text());
      while (query.next()) { }
      const double ms = static_cast<double>(timer.nsecsElapsed()) / 1'000'000.0;
      (index % 2 == 0 ? resetCache : warm).append(ms);
    }
    emitReport({{QStringLiteral("event"), QStringLiteral("foreground_sql_microbenchmark")},
                {QStringLiteral("label"), QStringLiteral(FS_DEDUP_CACHE_BENCHMARK_LABEL)},
                {QStringLiteral("query"), test.first},
                {QStringLiteral("rounds"), rounds},
                {QStringLiteral("warm_median_ms"), percentile(warm, 0.5)},
                {QStringLiteral("warm_p95_ms"), percentile(warm, 0.95)},
                {QStringLiteral("sqlite_cache_reset_median_ms"), percentile(resetCache, 0.5)},
                {QStringLiteral("sqlite_cache_reset_p95_ms"), percentile(resetCache, 0.95)},
                {QStringLiteral("os_cache_flushed"), false},
                {QStringLiteral("plan"), queryPlan(database, test.second)}});
  }
}

void collect(QSqlDatabase& database, const int maximumTransactions, const int maximumSeconds,
             const bool filePrefix, const bool requireComplete)
{
  require(scalar(database, QStringLiteral("SELECT count(*) FROM scan_discovery_sessions WHERE id=11")) == 1,
          QStringLiteral("The database is not a benchmark fixture."));
  const auto before = footprint(database);
  const QByteArray protectedBefore = preservedDigest(database);
  if (filePrefix)
  {
    // Prefix mode isolates ordinary terminal compact-file throughput. Full
    // maintenance/drain fixtures retain the seeded mixture of pending states.
    execute(database, QStringLiteral("UPDATE scan_discovery_files SET state=2 WHERE session_id=1"));
    execute(database, QStringLiteral(
      "UPDATE scan_discovery_gc_cursor SET phase=4,table_name='scan_discovery_files',"
      "cursor_kind=0,last_numeric_key=0,last_blob_key=X'' WHERE session_id=1"));
    checkpoint(database);
  }
  emitReport({{QStringLiteral("event"), QStringLiteral("gc_begin")},
              {QStringLiteral("label"), QStringLiteral(FS_DEDUP_CACHE_BENCHMARK_LABEL)},
              {QStringLiteral("file_prefix_only"), filePrefix},
              {QStringLiteral("prefix_terminal_compact_files"), filePrefix},
              {QStringLiteral("footprint"), before},
              {QStringLiteral("legacy_file_selection_plan"), queryPlan(database,
                QStringLiteral("SELECT id FROM scan_discovery_files WHERE session_id=1 AND id>0 ORDER BY id LIMIT 16"))},
              {QStringLiteral("index_order_file_selection_plan"), queryPlan(database,
                QStringLiteral("SELECT id FROM scan_discovery_files INDEXED BY idx_scan_discovery_files_pending "
                               "WHERE session_id=1 ORDER BY state,id LIMIT 16"))},
              {QStringLiteral("legacy_file_delete_plan"), queryPlan(database,
                QStringLiteral("DELETE FROM scan_discovery_files WHERE session_id=1 "
                               "AND id IN (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16)"))},
              {QStringLiteral("bounded_file_delete_plan"), queryPlan(database,
                QStringLiteral("DELETE FROM scan_discovery_files NOT INDEXED WHERE session_id=1 "
                               "AND id IN (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16)"))}});
  struct PhaseCost { qint64 transactions = 0; qint64 rows = 0; double milliseconds = 0; };
  std::map<int, PhaseCost> phases;
  QVector<double> durations;
  qint64 rows = 0;
  qint64 maxWalGrowth = 0;
  qint64 checkpoints = 0;
  bool more = true;
  QElapsedTimer elapsed;
  elapsed.start();
  qint64 lastReport = 0;
  QString error;
#ifndef FS_DEDUP_CACHE_BENCHMARK_BASELINE
  dedup::SupersededSessionGcContinuation continuation;
#endif
  for (int transaction = 0; more && transaction < maximumTransactions; ++transaction)
  {
    if (elapsed.elapsed() >= static_cast<qint64>(maximumSeconds) * 1'000)
      break;
    const qint64 walBefore = QFileInfo(database.databaseName() + QStringLiteral("-wal")).size();
    QElapsedTimer writer;
    writer.start();
    const auto result = dedup::DurableScanState::retireSupersededSessions(
      database, kCurrentSession, dedup::kMaximumSupersededSessionGcRows, &error
#ifndef FS_DEDUP_CACHE_BENCHMARK_BASELINE
      , 0, &continuation, dedup::kIdleCleanupWalBudgetBytes
#endif
    );
    const double milliseconds = static_cast<double>(writer.nsecsElapsed()) / 1'000'000.0;
    require(result.has_value(), error);
    durations.append(milliseconds);
    rows += result->rowsRemoved;
    auto& phase = phases[result->phase];
    ++phase.transactions;
    phase.rows += result->rowsRemoved;
    phase.milliseconds += milliseconds;
    const qint64 walAfter = QFileInfo(database.databaseName() + QStringLiteral("-wal")).size();
    maxWalGrowth = std::max(maxWalGrowth, std::max<qint64>(0, walAfter - walBefore));
    require(maxWalGrowth <= dedup::kIdleCleanupWalBudgetBytes + 4096,
            QStringLiteral("Observed transaction WAL growth exceeds the projected admission budget."));
    more = result->moreRemaining;
    if ((result->blockedByWal && result->rowsRemoved == 0)
        || walAfter >= 128LL * 1024LL * 1024LL)
    {
      checkpoint(database);
      ++checkpoints;
    }
    require(!result->blockedByLease && !result->blockedByUnresolvedIssues,
            QStringLiteral("Retired benchmark fixture unexpectedly has a safety blocker."));
    if (elapsed.elapsed() - lastReport >= 1'000)
    {
      lastReport = elapsed.elapsed();
      emitReport({{QStringLiteral("event"), QStringLiteral("gc_progress")},
                  {QStringLiteral("transactions"), transaction + 1},
                  {QStringLiteral("rows_removed"), rows},
                  {QStringLiteral("elapsed_ms"), elapsed.elapsed()},
                  {QStringLiteral("session"), result->sessionId},
                  {QStringLiteral("phase"), result->phase}});
    }
  }
  const qint64 totalMs = elapsed.elapsed();
  const bool preserved = protectedBefore == preservedDigest(database);
  require(preserved, QStringLiteral("Canonical/current/recovery rows changed during retired GC."));
  checkpoint(database);
  const auto after = footprint(database);
  QJsonObject phaseCosts;
  for (const auto& [phase, cost] : phases)
    phaseCosts.insert(QString::number(phase),
                      QJsonObject{{QStringLiteral("transactions"), cost.transactions},
                                  {QStringLiteral("rows"), cost.rows},
                                  {QStringLiteral("ms"), cost.milliseconds},
                                  {QStringLiteral("rows_per_ms"),
                                   static_cast<double>(cost.rows) / std::max(0.001, cost.milliseconds)}});
  if (!more)
  {
    for (const auto& table : {QStringLiteral("scan_discovery_files"), QStringLiteral("scan_discovery_file_spool"),
                             QStringLiteral("scan_discovery_candidate_membership"),
                             QStringLiteral("scan_discovery_membership_prefixes"),
                             QStringLiteral("scan_discovery_dirs")})
      require(scalar(database, QStringLiteral("SELECT count(*) FROM %1 WHERE session_id<>11").arg(table)) == 0,
              QStringLiteral("Retired rows were left behind in ") + table);
  }
  emitReport({{QStringLiteral("event"), QStringLiteral("gc_complete")},
              {QStringLiteral("label"), QStringLiteral(FS_DEDUP_CACHE_BENCHMARK_LABEL)},
              {QStringLiteral("transactions"), static_cast<qint64>(durations.size())},
              {QStringLiteral("rows_removed"), rows},
              {QStringLiteral("elapsed_ms"), totalMs},
              {QStringLiteral("rows_per_second"), static_cast<double>(rows) * 1'000.0 / static_cast<double>(std::max<qint64>(1, totalMs))},
              {QStringLiteral("writer_median_ms"), percentile(durations, 0.5)},
              {QStringLiteral("writer_p95_ms"), percentile(durations, 0.95)},
              {QStringLiteral("writer_max_ms"), percentile(durations, 1.0)},
              {QStringLiteral("max_transaction_wal_growth_bytes"), maxWalGrowth},
              {QStringLiteral("checkpoints"), checkpoints},
              {QStringLiteral("phases"), phaseCosts},
              {QStringLiteral("more_remaining"), more},
              {QStringLiteral("finished_retired_sessions"), scalar(database,
                QStringLiteral("SELECT count(*) FROM scan_discovery_gc_cursor WHERE session_id<>11 AND phase=10"))},
              {QStringLiteral("preserved"), preserved},
              {QStringLiteral("preserved_sha256"), QString::fromLatin1(protectedBefore.toHex())},
              {QStringLiteral("before"), before},
              {QStringLiteral("after"), after}});
  require(!requireComplete || !more, QStringLiteral("Full drain did not finish within its bounded run allowance."));
}

#ifndef FS_DEDUP_CACHE_BENCHMARK_BASELINE
// User plus kernel time of the whole process; -1 where unmeasured.
qint64 processCpuMs()
{
#ifdef Q_OS_WIN
  FILETIME created{};
  FILETIME exited{};
  FILETIME kernel{};
  FILETIME user{};
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
    return -1;
  const auto ticks = [](const FILETIME& time) {
    return (static_cast<qint64>(time.dwHighDateTime) << 32) | static_cast<qint64>(time.dwLowDateTime);
  };
  return (ticks(kernel) + ticks(user)) / 10'000;
#else
  return -1;
#endif
}

// The process's peak commit charge so far; -1 where unmeasured.
qint64 peakCommitBytes()
{
#ifdef Q_OS_WIN
  PROCESS_MEMORY_COUNTERS counters{};
  // The kernel32 export: no psapi.lib to link.
  return K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, static_cast<DWORD>(sizeof(counters)))
           ? static_cast<qint64>(counters.PeakPagefileUsage)
           : -1;
#else
  return -1;
#endif
}

// The pragmas DuplicateQueryService gives the connection that builds a summary.
QSqlDatabase openSummarySource(const QString& connectionName, const QString& uri)
{
  QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  database.setDatabaseName(uri);
  database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_URI"));
  require(database.open(), QStringLiteral("The source database could not be opened read-only."));
  require(dedup::enableAndVerifyForeignKeys(database),
          QStringLiteral("Foreign-key enforcement could not be enabled."));
  execute(database, QStringLiteral("PRAGMA busy_timeout = 100"));
  execute(database, QStringLiteral("PRAGMA query_only = ON"));
  return database;
}

// Builds, pages and patches one summary through the production functions.
// Reports counts and milliseconds; a private source also gets no error text.
void measureGroupsSummary(QSqlDatabase& source, const QString& summaryPath, const QStringList& scopes,
                          const QStringList& excludedScopes, const bool privateSource)
{
  // Opt-in, dump only: offline SQL timing with a release SQLite. The file holds scope values; keep it private.
  if (const QString dumpPath = qEnvironmentVariable("FSDC_BENCH_DUMP_SQL"); !dumpPath.isEmpty())
  {
    QFile dump(dumpPath);
    require(dump.open(QIODevice::WriteOnly | QIODevice::Truncate), QStringLiteral("The SQL dump could not be written."));
    dump.write(QJsonDocument(QJsonObject{
      {QStringLiteral("step2_sql"), DatabaseManager::duplicateGroupsAggregateSqlForTesting(
                                      source, dedup::MediaMode::Both,
                                      DatabaseManager::DuplicateGroupsAggregateSource::SummaryCandidates,
                                      scopes, excludedScopes)},
      {QStringLiteral("values"), QJsonArray::fromStringList(dedup::buildScopeLikeFilter(scopes).values
                                                           + dedup::buildScopeLikeFilter(excludedScopes).values)}})
                 .toJson());
    return;
  }
  const std::function<QString()> cacheKey = []() { return QStringLiteral("groups-summary-benchmark"); };
  const auto detail = [privateSource](const QString& message) {
    return privateSource ? QString() : QStringLiteral(": ") + message;
  };
  QStringList phases;
  QString error;
  QElapsedTimer timer;
  const qint64 cpuBefore = processCpuMs();
  timer.start();
  const bool built = DatabaseManager::buildDuplicateGroupsSummaryFromDatabase(
    source, summaryPath, cacheKey, dedup::MediaMode::Both, scopes, excludedScopes, &error, nullptr,
    &phases);
  const qint64 buildMs = timer.elapsed();
  const qint64 cpuAfter = processCpuMs();
  require(built, QStringLiteral("The summary build failed") + detail(error));
  // Peak commit is process-wide: in synthetic mode it also covers seeding.
  QJsonObject report{{QStringLiteral("event"), QStringLiteral("groups_summary")},
                     {QStringLiteral("label"), QStringLiteral(FS_DEDUP_CACHE_BENCHMARK_LABEL)},
                     {QStringLiteral("scopes"), scopes.size()},
                     {QStringLiteral("exclusions"), excludedScopes.size()},
                     {QStringLiteral("build_ms"), buildMs},
                     {QStringLiteral("build_phase_ms"), phases.join(QLatin1Char(' '))},
                     {QStringLiteral("build_process_cpu_ms"), cpuBefore < 0 ? -1 : cpuAfter - cpuBefore},
                     {QStringLiteral("peak_commit_bytes"), peakCommitBytes()},
                     {QStringLiteral("summary_bytes"), QFileInfo(summaryPath).size()}};
  QJsonObject pageMs;
  QStringList patchKeys;
  const QString readerName = QStringLiteral("groups_summary_benchmark_reader");
  {
    QSqlDatabase summary = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), readerName);
    summary.setDatabaseName(summaryPath);
    summary.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    require(summary.open(), QStringLiteral("The summary could not be opened."));
    execute(summary, QStringLiteral("PRAGMA query_only = ON"));
    // Ordered rows with each storage class, plus the count: equal digests mean identical summaries.
    report.insert(
      QStringLiteral("summary_digest"),
      QString::fromLatin1(
        QCryptographicHash::hash(
          queryDigest(summary, QStringLiteral(
                                 "SELECT *,typeof(hash),typeof(size_bytes),typeof(media_type),typeof(width),"
                                 "typeof(height),typeof(copies),typeof(total_size),typeof(oldest_touch),"
                                 "typeof(newest_touch),typeof(sample_path),typeof(contains_partial) "
                                 "FROM groups ORDER BY hash,size_bytes,media_type,width,height"))
            + queryDigest(summary, QStringLiteral("SELECT total_count FROM summary_meta")),
          QCryptographicHash::Sha256)
          .toHex()));
    report.insert(QStringLiteral("groups_G"), scalar(summary, QStringLiteral("SELECT COUNT(*) FROM groups")));
    report.insert(QStringLiteral("copies_D"),
                  scalar(summary, QStringLiteral("SELECT COALESCE(SUM(copies),0) FROM groups")));
    for (int sort = 0; sort <= 7; ++sort)
    {
      timer.start();
      QString failure;
      qint64 matching = 0;
      const auto page = DatabaseManager::loadDuplicateGroupsSummaryFromDatabase(
        summary, 200, 0, sort, &failure, nullptr, 2, &matching);
      pageMs.insert(QString::number(sort), timer.elapsed());
      require(failure.isEmpty() && matching >= page.size(),
              QStringLiteral("A summary page read failed") + detail(failure));
    }
    QSqlQuery keys(summary);
    require(keys.exec(QStringLiteral("SELECT hash,size_bytes,media_type,width,height FROM groups LIMIT 100")),
            QStringLiteral("The patch keys could not be read."));
    while (keys.next())
      patchKeys << dedup::buildGroupKey(
        QString::fromLatin1(keys.value(0).toByteArray().toHex()), keys.value(1).toLongLong(),
        static_cast<dedup::MediaType>(keys.value(2).toInt()), keys.value(3).toInt(), keys.value(4).toInt());
  }
  QSqlDatabase::removeDatabase(readerName);
  report.insert(QStringLiteral("page_200_ms_by_sort"), pageMs);
  if (!patchKeys.isEmpty())
  {
    phases.clear();
    timer.start();
    const bool patched = DatabaseManager::patchDuplicateGroupsSummaryInDatabase(
      source, summaryPath, cacheKey, cacheKey, patchKeys, dedup::MediaMode::Both, scopes, excludedScopes,
      &error, nullptr, &phases);
    report.insert(QStringLiteral("patch_ms"), timer.elapsed());
    report.insert(QStringLiteral("patch_phase_ms"), phases.join(QLatin1Char(' ')));
    report.insert(QStringLiteral("patch_keys"), patchKeys.size());
    require(patched, QStringLiteral("The summary patch failed") + detail(error));
  }
  // Empty stand-ins for the TEMP tables the build and the patch create and drop.
  execute(source, QStringLiteral("PRAGMA query_only = OFF"));
  execute(source, QStringLiteral(
    "CREATE TEMP TABLE eligible_dirs("
    "dir_id INTEGER PRIMARY KEY,dir_path TEXT NOT NULL,needs_leaf_check INTEGER NOT NULL)"));
  execute(source, QStringLiteral(
    "CREATE TEMP TABLE group_summary_candidates("
    "candidate_hash BLOB,candidate_size INTEGER,candidate_media INTEGER,"
    "candidate_width INTEGER,candidate_height INTEGER,candidate_copies INTEGER,"
    "PRIMARY KEY(candidate_hash,candidate_size,candidate_media,candidate_width,candidate_height)) WITHOUT ROWID"));
  execute(source, QStringLiteral(
    "CREATE TEMP TABLE group_summary_patch("
    "candidate_hash BLOB,candidate_size INTEGER,candidate_media INTEGER,"
    "candidate_width INTEGER,candidate_height INTEGER,"
    "PRIMARY KEY(candidate_hash,candidate_size,candidate_media,candidate_width,candidate_height)) WITHOUT ROWID"));
  const QStringList values =
    dedup::buildScopeLikeFilter(scopes).values + dedup::buildScopeLikeFilter(excludedScopes).values;
  using Source = DatabaseManager::DuplicateGroupsAggregateSource;
  report.insert(QStringLiteral("step2_plan"),
                queryPlan(source, DatabaseManager::duplicateGroupsAggregateSqlForTesting(
                                    source, dedup::MediaMode::Both, Source::SummaryCandidates, scopes,
                                    excludedScopes), {}));
  report.insert(QStringLiteral("patch_plan"),
                queryPlan(source, DatabaseManager::duplicateGroupsAggregateSqlForTesting(
                                    source, dedup::MediaMode::Both, Source::SummaryPatchSignatures, scopes,
                                    excludedScopes), values));
  execute(source, QStringLiteral("DROP TABLE temp.eligible_dirs"));
  execute(source, QStringLiteral("DROP TABLE temp.group_summary_candidates"));
  execute(source, QStringLiteral("DROP TABLE temp.group_summary_patch"));
  execute(source, QStringLiteral("PRAGMA query_only = ON"));
  emitReport(report);
}

void groupsSummarySynthetic(const QString& path, const qint64 rows, const int duplicateEvery,
                            const int scopeCount, const int exclusionCount, const int pathLength)
{
  require(QFileInfo(path).fileName().startsWith(QStringLiteral("cache-reclamation-")),
          QStringLiteral("Fixture filename must begin cache-reclamation-."));
  const QString summaryPath = path + QStringLiteral(".groups-summary");
  require(!QFileInfo::exists(path) && !QFileInfo::exists(summaryPath),
          QStringLiteral("Groups-summary seeding refuses replacement."));
  const QString root = QStringLiteral("C:/groups-summary-benchmark/scope-");
  QStringList scopes;
  for (int scope = 0; scope < scopeCount; ++scope)
    scopes << root + QString::number(scope);
  QStringList excludedScopes;
  for (int exclusion = 0; exclusion < exclusionCount; ++exclusion)
    excludedScopes << root + QString::number(exclusion % scopeCount) + QStringLiteral("/excluded-")
                        + QString::number(exclusion);
  const QString writerName = QStringLiteral("groups_summary_benchmark_writer");
  const QString sourceName = QStringLiteral("groups_summary_benchmark_source");
  {
    QSqlDatabase writer = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), writerName);
    writer.setDatabaseName(path);
    require(writer.open(), writer.lastError().text());
    execute(writer, QStringLiteral("PRAGMA application_id=1178882626"));
    execute(writer, QStringLiteral("PRAGMA foreign_keys=ON"));
    execute(writer, QStringLiteral("PRAGMA cache_size=-262144"));
    QString error;
    require(dedup::ensureDatabaseSchema(writer, &error), error);
    QElapsedTimer timer;
    timer.start();
    execute(writer, QStringLiteral("BEGIN IMMEDIATE"));
    execute(writer, QStringLiteral(
      "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode) VALUES(1,0,1,0)"));
    {
      // Populate normalized file_directories first so every row has canonical
      // lowercase dir_path and UTF-16LE dir_key before seeding 500k+ files.
      execute(writer, QStringLiteral(
        "CREATE TEMP TABLE bench_dir_map(raw_dir TEXT PRIMARY KEY, dir_id INTEGER NOT NULL)"));
      const qint64 side = static_cast<qint64>(std::ceil(std::sqrt(static_cast<double>(rows))));
      {
        QSqlQuery rawDirs(writer);
        const bool rawPrepared = rawDirs.prepare(QStringLiteral(
          "WITH RECURSIVE p(total,scopes,exclusions,side) AS (SELECT ?,?,?,?),"
          "k(i) AS (SELECT 0 UNION ALL SELECT i+1 FROM k WHERE i+1<(SELECT side FROM p)),"
          "seq(n) AS (SELECT a.i*(SELECT side FROM p)+b.i FROM k AS a CROSS JOIN k AS b) "
          "SELECT DISTINCT "
          "'C:/groups-summary-benchmark/scope-'||CASE WHEN exclusions>0 AND n % 97=0 "
          "THEN ((n/97) % exclusions % scopes)||'/excluded-'||((n/97) % exclusions) "
          "ELSE (n % scopes) END||'/dir-'||(n/1000 % 1000)||'/' AS dir "
          "FROM seq CROSS JOIN p WHERE n<total"));
        require(rawPrepared, rawDirs.lastError().text());
        rawDirs.addBindValue(rows);
        rawDirs.addBindValue(scopeCount);
        rawDirs.addBindValue(exclusionCount);
        rawDirs.addBindValue(side);
        require(rawDirs.exec(), rawDirs.lastError().text());

        QSqlQuery mapInsert(writer);
        require(
          mapInsert.prepare(QStringLiteral("INSERT INTO temp.bench_dir_map(raw_dir, dir_id) VALUES(?, ?)")),
          mapInsert.lastError().text());
        while (rawDirs.next())
        {
          const QString rawDir = rawDirs.value(0).toString();
          const auto split = dedup::splitCanonicalFilePath(rawDir + QStringLiteral("probe.jpg"));
          require(split.has_value(), QStringLiteral("Benchmark dir split failed."));
          qint64 dirId = 0;
          require(
            dedup::ensureFileDirectoryId(writer, split->dirPath, split->dirKey, &dirId, &error),
            error);
          mapInsert.bindValue(0, rawDir);
          mapInsert.bindValue(1, dirId);
          require(mapInsert.exec(), mapInsert.lastError().text());
          mapInsert.finish();
        }
        require(!rawDirs.lastError().isValid(), rawDirs.lastError().text());
      }
      // Row n shares hash h with row n-1 when n is a multiple of K. Every 97th
      // row lies under an excluded folder; paths are padded to the length L.
      QSqlQuery seedFiles(writer);
      const bool prepared = seedFiles.prepare(QStringLiteral(
        "WITH RECURSIVE p(total,every,scopes,exclusions,len,side) AS (SELECT ?,?,?,?,?,?),"
        "k(i) AS (SELECT 0 UNION ALL SELECT i+1 FROM k WHERE i+1<(SELECT side FROM p)),"
        "seq(n) AS (SELECT a.i*(SELECT side FROM p)+b.i FROM k AS a CROSS JOIN k AS b),"
        "r(n,h,dir) AS (SELECT n,CASE WHEN n>0 AND n % every=0 THEN n-1 ELSE n END,"
        "'C:/groups-summary-benchmark/scope-'||CASE WHEN exclusions>0 AND n % 97=0 "
        "THEN ((n/97) % exclusions % scopes)||'/excluded-'||((n/97) % exclusions) "
        "ELSE (n % scopes) END||'/dir-'||(n/1000 % 1000)||'/' "
        "FROM seq CROSS JOIN p WHERE n<total) "
        "INSERT INTO files(dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
        "created_ms,modified_ms,last_seen_run,discovery_session_id) "
        "SELECT dm.dir_id,"
        "substr(hex(zeroblob(p.len)),1,max(0,p.len-length(r.dir)-length(r.n||'.jpg')))||r.n||'.jpg',"
        "CAST(printf('%032d',r.h) AS BLOB),4096+r.h % 65536,1+(r.h % 5=0),"
        "640+r.h % 3,480,CASE WHEN r.h % 11=0 THEN 0 ELSE 1000+r.h END,2000+r.n,1,0 "
        "FROM r CROSS JOIN p JOIN temp.bench_dir_map AS dm ON dm.raw_dir=r.dir"));
      require(prepared, seedFiles.lastError().text());
      seedFiles.addBindValue(rows);
      seedFiles.addBindValue(duplicateEvery);
      seedFiles.addBindValue(scopeCount);
      seedFiles.addBindValue(exclusionCount);
      seedFiles.addBindValue(pathLength);
      seedFiles.addBindValue(side);
      const bool seeded = seedFiles.exec();
      require(seeded, seedFiles.lastError().text());
      execute(writer, QStringLiteral("DROP TABLE temp.bench_dir_map"));
    }
    execute(writer, QStringLiteral("COMMIT"));
    require(scalar(writer, QStringLiteral("SELECT count(*) FROM files")) == rows,
            QStringLiteral("Incorrect groups-summary fixture count."));
    // The application's cache is WAL; the writer stays open like the app's.
    execute(writer, QStringLiteral("PRAGMA journal_mode=WAL"));
    emitReport({{QStringLiteral("event"), QStringLiteral("groups_summary_seed")},
                {QStringLiteral("rows"), rows},
                {QStringLiteral("duplicate_every"), duplicateEvery},
                {QStringLiteral("path_length"), pathLength},
                {QStringLiteral("elapsed_ms"), timer.elapsed()},
                {QStringLiteral("database_bytes"), QFileInfo(path).size()}});
    {
      QSqlDatabase source = openSummarySource(
        sourceName, QString::fromUtf8(QUrl::fromLocalFile(path).toEncoded()) + QStringLiteral("?mode=ro"));
      measureGroupsSummary(source, summaryPath, scopes, excludedScopes, false);
    }
    QSqlDatabase::removeDatabase(sourceName);
  }
  QSqlDatabase::removeDatabase(writerName);
}

void groupsSummaryReal(
  const QString& cachePath, const QString& scopesPath, const QString& summaryPath, const bool acceptStaleWal)
{
  // Every message here is fixed text: nothing may print a path or a bound value.
  const QFileInfo cache(cachePath);
  require(cache.isFile(), QStringLiteral("The cache file does not exist."));
  const QFileInfo wal(cache.absoluteFilePath() + QStringLiteral("-wal"));
  // immutable=1 ignores the WAL, so its newest commits are not seen; acceptable for timing only.
  require(acceptStaleWal || !wal.exists() || wal.size() == 0,
          QStringLiteral("Refusing a cache with a non-empty WAL; close the application first."));
  if (wal.exists() && wal.size() > 0)
    QTextStream(stderr) << "warning: non-empty WAL ignored; timings only, counts may miss the newest commits\n";
  require(!QFileInfo::exists(summaryPath), QStringLiteral("The summary path must not exist yet."));
  const QString cacheFolder = cache.canonicalPath();
  const QString summaryFolder = QFileInfo(summaryPath).absoluteDir().canonicalPath();
  const auto withSlash = [](const QString& folder) {
    return folder.endsWith(QLatin1Char('/')) ? folder : folder + QLatin1Char('/');
  };
  require(!cacheFolder.isEmpty() && !summaryFolder.isEmpty()
            && !withSlash(summaryFolder).startsWith(withSlash(cacheFolder), Qt::CaseInsensitive),
          QStringLiteral("The summary must be in an existing folder outside the cache's folder."));
  QFile scopesFile(scopesPath);
  require(scopesFile.open(QIODevice::ReadOnly | QIODevice::Text),
          QStringLiteral("The scopes file could not be read."));
  QStringList scopes;
  QStringList excludedScopes;
  QTextStream lines(&scopesFile);
  while (!lines.atEnd())
  {
    const QString line = lines.readLine().trimmed();
    if (line.startsWith(QStringLiteral("scope ")))
      scopes << QDir::cleanPath(line.mid(6).trimmed());
    else if (line.startsWith(QStringLiteral("exclude ")))
      excludedScopes << QDir::cleanPath(line.mid(8).trimmed());
    else
      require(line.isEmpty(), QStringLiteral("Each scopes-file line must start with scope or exclude."));
  }
  require(!scopes.isEmpty(), QStringLiteral("The scopes file names no scope."));
  const QString sourceName = QStringLiteral("groups_summary_benchmark_real");
  {
    // immutable=1: no locks, no journal, no WAL lookups, so nothing is written.
    QSqlDatabase source = openSummarySource(
      sourceName, QString::fromUtf8(QUrl::fromLocalFile(cache.absoluteFilePath()).toEncoded())
                    + QStringLiteral("?mode=ro&immutable=1"));
    measureGroupsSummary(source, summaryPath, scopes, excludedScopes, true);
  }
  QSqlDatabase::removeDatabase(sourceName);
}
#endif
} // namespace

int main(int argc, char** argv)
{
  QCoreApplication app(argc, argv);
  QCoreApplication::setApplicationName(QStringLiteral("FS Dedup Cache Reclamation Benchmark"));
  QCommandLineParser parser;
  parser.setApplicationDescription(QStringLiteral(
    "Mutates only an explicitly named synthetic benchmark fixture; never use a user cache. "
    "--groups-summary-real only reads a cache, opened immutable and read-only."));
  parser.addHelpOption();
  parser.addOption({QStringLiteral("groups-summary"),
                    QStringLiteral("Seed a fresh synthetic cache at --database and time the duplicate-group summary.")});
  parser.addOption({QStringLiteral("rows"), QStringLiteral("Synthetic file rows."), QStringLiteral("count"), QStringLiteral("2000000")});
  parser.addOption({QStringLiteral("duplicate-every"), QStringLiteral("Every K-th row shares the previous row's hash."),
                    QStringLiteral("count"), QStringLiteral("4")});
  parser.addOption({QStringLiteral("scopes"), QStringLiteral("Synthetic scope roots."), QStringLiteral("count"), QStringLiteral("5")});
  parser.addOption({QStringLiteral("exclusions"), QStringLiteral("Synthetic excluded folders."), QStringLiteral("count"), QStringLiteral("14")});
  parser.addOption({QStringLiteral("path-length"), QStringLiteral("Synthetic path length."), QStringLiteral("count"), QStringLiteral("90")});
  parser.addOption({QStringLiteral("groups-summary-real"),
                    QStringLiteral("Time the summary on a closed cache, read-only; prints counts and ms only."),
                    QStringLiteral("cache")});
  parser.addOption({QStringLiteral("scopes-file"), QStringLiteral("Lines 'scope <path>' and 'exclude <path>'."),
                    QStringLiteral("path")});
  parser.addOption({QStringLiteral("summary"), QStringLiteral("Scratch summary path outside the cache's folder."),
                    QStringLiteral("path")});
  parser.addOption({QStringLiteral("accept-stale-wal"),
                    QStringLiteral("--groups-summary-real: time a cache whose WAL is not empty (WAL is ignored).")});
  parser.addOption({QStringLiteral("database"), QStringLiteral("Explicit synthetic fixture path."), QStringLiteral("path")});
  parser.addOption({QStringLiteral("mode"), QStringLiteral("seed, prefix, slice, drain, foreground; opt-in maintenance or maintenance-drain."), QStringLiteral("mode")});
  parser.addOption({QStringLiteral("transactions"), QStringLiteral("Maximum GC transactions."), QStringLiteral("count"), QStringLiteral("256")});
  parser.addOption({QStringLiteral("seconds"), QStringLiteral("Maximum time before admitting another transaction."), QStringLiteral("count"), QStringLiteral("1800")});
  parser.addOption({QStringLiteral("files-per-session"),
                    QStringLiteral("Seeded files, spool rows, and memberships per retired session (10000..100000)."),
                    QStringLiteral("count"), QString::number(kCandidatesPerSession)});
  parser.addOption({QStringLiteral("rounds"), QStringLiteral("Foreground samples per cache state."), QStringLiteral("count"), QStringLiteral("101")});
  parser.process(app);
  try
  {
#ifndef FS_DEDUP_CACHE_BENCHMARK_BASELINE
    if (parser.isSet(QStringLiteral("groups-summary-real")))
    {
      require(parser.isSet(QStringLiteral("scopes-file")) && parser.isSet(QStringLiteral("summary")),
              QStringLiteral("--groups-summary-real needs --scopes-file and --summary."));
      groupsSummaryReal(parser.value(QStringLiteral("groups-summary-real")),
                        parser.value(QStringLiteral("scopes-file")), parser.value(QStringLiteral("summary")),
                        parser.isSet(QStringLiteral("accept-stale-wal")));
      return 0;
    }
    if (parser.isSet(QStringLiteral("groups-summary")))
    {
      bool rowsValid = false;
      bool everyValid = false;
      bool scopesValid = false;
      bool exclusionsValid = false;
      bool lengthValid = false;
      const qint64 rows = parser.value(QStringLiteral("rows")).toLongLong(&rowsValid);
      const int every = parser.value(QStringLiteral("duplicate-every")).toInt(&everyValid);
      const int scopes = parser.value(QStringLiteral("scopes")).toInt(&scopesValid);
      const int exclusions = parser.value(QStringLiteral("exclusions")).toInt(&exclusionsValid);
      const int length = parser.value(QStringLiteral("path-length")).toInt(&lengthValid);
      require(rowsValid && rows > 0 && everyValid && every >= 2 && scopesValid && scopes >= 1
                && exclusionsValid && exclusions >= 0 && lengthValid && length > 0 && length <= 4096,
              QStringLiteral("Groups-summary sizes must be positive (--duplicate-every at least 2)."));
      require(parser.isSet(QStringLiteral("database")), QStringLiteral("An explicit fixture path is required."));
      groupsSummarySynthetic(QFileInfo(parser.value(QStringLiteral("database"))).absoluteFilePath(), rows,
                             every, scopes, exclusions, length);
      return 0;
    }
#endif
    const QString path = QFileInfo(parser.value(QStringLiteral("database"))).absoluteFilePath();
    const QString mode = parser.value(QStringLiteral("mode"));
    require(parser.isSet(QStringLiteral("database")) && !path.isEmpty(), QStringLiteral("An explicit fixture path is required."));
    QStringList modes{QStringLiteral("seed"), QStringLiteral("prefix"), QStringLiteral("slice"), QStringLiteral("drain"), QStringLiteral("foreground")};
#ifdef FS_DEDUP_CACHE_BENCHMARK_MAINTENANCE
    modes << QStringLiteral("maintenance") << QStringLiteral("maintenance-drain");
#endif
    require(modes.contains(mode), QStringLiteral("Select an enabled benchmark mode: ") + modes.join(QStringLiteral(", ")));
    require(mode == QStringLiteral("seed") ? !QFileInfo::exists(path) : QFileInfo::exists(path),
            QStringLiteral("Seed refuses replacement; other modes require an existing fixture."));
    require(QFileInfo(path).fileName().startsWith(QStringLiteral("cache-reclamation-")),
            QStringLiteral("Fixture filename must begin cache-reclamation-."));
    require(parser.value(QStringLiteral("transactions")).toInt() > 0
              && parser.value(QStringLiteral("seconds")).toInt() > 0
              && parser.value(QStringLiteral("rounds")).toInt() > 0,
            QStringLiteral("Run limits must be positive integers."));
    bool candidateCountValid = false;
    const int candidatesPerSession = parser.value(QStringLiteral("files-per-session")).toInt(&candidateCountValid);
    require(candidateCountValid && candidatesPerSession >= 10'000 && candidatesPerSession <= kCandidatesPerSession,
            QStringLiteral("--files-per-session must be an integer between 10000 and 100000."));
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"));
    database.setDatabaseName(path);
    require(database.open(), database.lastError().text());
    if (mode == QStringLiteral("seed"))
    {
      // This must precede even application_id: that header write initializes
      // the database, after which SQLite ignores the auto_vacuum assignment.
      execute(database, QStringLiteral("PRAGMA auto_vacuum=INCREMENTAL"));
      require(scalar(database, QStringLiteral("PRAGMA auto_vacuum")) == 2,
              QStringLiteral("Synthetic fixture must support incremental reclamation."));
      execute(database, QStringLiteral("PRAGMA application_id=1178882626"));
    }
    else
      require(scalar(database, QStringLiteral("PRAGMA application_id")) == 1178882626,
              QStringLiteral("Refusing a database without the synthetic benchmark identity."));
    execute(database, QStringLiteral("PRAGMA foreign_keys=ON"));
    execute(database, QStringLiteral("PRAGMA busy_timeout=250"));
    execute(database, QStringLiteral("PRAGMA cache_size=-32768"));
    execute(database, QStringLiteral("PRAGMA journal_mode=WAL"));
    execute(database, QStringLiteral("PRAGMA synchronous=FULL"));
    execute(database, QStringLiteral("PRAGMA wal_autocheckpoint=0"));
    if (mode == QStringLiteral("seed"))
      seed(database, candidatesPerSession);
    else if (mode == QStringLiteral("foreground"))
      foreground(database, parser.value(QStringLiteral("rounds")).toInt());
#ifdef FS_DEDUP_CACHE_BENCHMARK_MAINTENANCE
    else if (mode == QStringLiteral("maintenance") || mode == QStringLiteral("maintenance-drain"))
      maintenance(database,
                  mode == QStringLiteral("maintenance-drain") ? 1'000'000 : parser.value(QStringLiteral("transactions")).toInt(),
                  parser.value(QStringLiteral("seconds")).toInt(),
                  mode == QStringLiteral("maintenance-drain"));
#endif
    else
      collect(database,
              mode == QStringLiteral("drain") ? 1'000'000 : parser.value(QStringLiteral("transactions")).toInt(),
              parser.value(QStringLiteral("seconds")).toInt(),
              mode == QStringLiteral("prefix"), mode == QStringLiteral("drain"));
    database.close();
    return 0;
  }
  catch (const std::exception& failure)
  {
    emitReport({{QStringLiteral("event"), QStringLiteral("error")},
                {QStringLiteral("message"), QString::fromUtf8(failure.what())}});
    return 1;
  }
}
