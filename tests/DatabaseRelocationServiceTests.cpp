#include "DatabaseRelocationService.h"
#include "DatabaseSchema.h"
#include "DatabaseStorageLocation.h"
#include "TrashJournal.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtTest/QTest>
#include <cstring>

namespace {

class ScopedDatabase final
{
private:
  QString m_name;

public:
  explicit ScopedDatabase(const QString& path, const bool readOnly = false)
    : m_name(QStringLiteral("relocation_test_%1").arg(QUuid::createUuid().toString(QUuid::Id128)))
    , database(QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_name))
  {
    if (readOnly)
    {
      database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    }
    database.setDatabaseName(path);
  }

  ~ScopedDatabase()
  {
    database.close();
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_name);
  }

  QSqlDatabase database;
};

bool execute(QSqlDatabase& database, const QString& sql, QString* errorMessage)
{
  QSqlQuery query(database);
  if (query.exec(sql))
  {
    return true;
  }
  if (errorMessage != nullptr)
  {
    *errorMessage = query.lastError().text();
  }
  return false;
}

bool leaveDeleteJournalMode(QSqlDatabase& database, QString* errorMessage)
{
  QSqlQuery checkpoint(database);
  if (!checkpoint.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")))
  {
    *errorMessage = checkpoint.lastError().text();
    return false;
  }
  checkpoint.finish();
  QSqlQuery mode(database);
  if (
    !mode.exec(QStringLiteral("PRAGMA journal_mode=DELETE")) || !mode.next()
    || mode.value(0).toString().compare(QStringLiteral("delete"), Qt::CaseInsensitive) != 0)
  {
    *errorMessage = mode.lastError().isValid()
                      ? mode.lastError().text()
                      : QStringLiteral("SQLite refused DELETE journal mode.");
    return false;
  }
  return true;
}

bool createCurrentFixture(const QString& path, QString* errorMessage)
{
  ScopedDatabase fixture(path);
  if (!fixture.database.open())
  {
    *errorMessage = fixture.database.lastError().text();
    return false;
  }
  if (!dedup::initializeEmptyDatabaseSchema(fixture.database, errorMessage))
  {
    return false;
  }
  const auto journal = TrashJournal::ensureSchema(fixture.database);
  if (!journal)
  {
    *errorMessage = journal.error().message;
    return false;
  }
  qint64 dirId = 0;
  QString leafName;
  if (!dedup::ensureFileDirectoryForPath(
        fixture.database, u"C:/pictures/a.jpg", &dirId, &leafName, errorMessage))
  {
    return false;
  }
  const QStringList statements{
    QStringLiteral(
      "INSERT INTO scan_runs(id,started_ms,finished_ms,media_mode,is_partial) "
      "VALUES(1,10,20,0,1)"),
    QStringLiteral(
      "INSERT INTO files("
      "file_id,dir_id,leaf_name,hash,size_bytes,media_type,last_seen_run,discovery_session_id,"
      "physical_file_id) VALUES(1,%1,'a.jpg',"
      "X'0123456789012345678901234567890123456789012345678901234567890123',10,1,1,0,"
      "X'01010101010101010101010101010101')").arg(dirId),
    QStringLiteral(
      "INSERT INTO trash_operations("
      "operation_id,state,created_at_ms,updated_at_ms,finished_at_ms,error) "
      "VALUES(7,'reconciled',10,20,20,'')"),
    QStringLiteral(
      "INSERT INTO trash_items("
      "item_id,operation_id,ordinal,state,original_path,staged_path,path_key,volume_serial,"
      "file_id,expected_sha256,error,created_at_ms,updated_at_ms) "
      "VALUES(11,7,0,'reconciled','C:/pictures/a.jpg','','c:/pictures/a.jpg',"
      "X'0000000000000000',X'01010101010101010101010101010101',"
      "X'0202020202020202020202020202020202020202020202020202020202020202','',10,20)"),
  };
  for (const QString& statement : statements)
  {
    if (!execute(fixture.database, statement, errorMessage))
    {
      return false;
    }
  }
  return leaveDeleteJournalMode(fixture.database, errorMessage);
}

dedup::DatabaseRelocationService::DestinationVolume acceptableVolume(const QString& fileSystem)
{
  dedup::DatabaseRelocationService::DestinationVolume volume;
  volume.valid = true;
  volume.ready = true;
  volume.readOnly = false;
  volume.localFixed = true;
  volume.bytesAvailable = 100LL * 1024LL * 1024LL * 1024LL;
  volume.rootPath = QStringLiteral("D:/");
  volume.fileSystem = fileSystem;
  return volume;
}

dedup::DatabaseRelocationService::InspectRequest
  requestFor(const QString& source, const QString& directory)
{
  dedup::DatabaseRelocationService::InspectRequest request;
  request.sourceDatabasePath = source;
  request.destinationDirectory = directory;
  request.operatingReserveBytes = 0;
  request.hooks.volumeProbe = [](const QString&) {
    return acceptableVolume(QStringLiteral("NTFS"));
  };
  request.hooks.writeProbe = [](const QString&, QString*) { return true; };
  return request;
}

qint64 scalar(const QString& path, const QString& sql)
{
  ScopedDatabase database(path, true);
  if (!database.database.open())
  {
    return -1;
  }
  QSqlQuery query(database.database);
  return query.exec(sql) && query.next() ? query.value(0).toLongLong() : -1;
}

}  // namespace

class DatabaseRelocationServiceTests final : public QObject
{
  Q_OBJECT

private slots:
  void candidateInspectionEnforcesVolumeAndReservePolicy();
  void hostilePageBudgetIsRejectedBeforeVolumeProbe();
  void oversizedEstimateIsRejectedBeforeVolumeProbe();
  void existingCandidateEnforcesVolumePolicy();
  void sourceFootprintIncludesSqliteSidecars();
  void sourceFootprintRejectsNonRegularSidecar();
  void sourceSidecarsFailClosed();
  void existingSnapshotCopiesAndPublishesWithoutChangingSource();
  void existingSnapshotRejectsSameSizedTemporaryContentSubstitution();
  void publishRejectsPreparedFileAndParentIdentitySubstitution();
  void cancellationRemovesDestinationTemporaryState();
  void freshV8PreservesTrashAndDetachesConfiguration();
  void validationRejectsCorruptInput();
  void rollbackRequiresExplicitConfirmation();
  void rollbackRejectsDestinationIdentitySubstitution();
  void publishReusesVerifiedPreparedSnapshotAndFailsClosedOnInPlaceTampering();
  void compatibilityGuardFromEarlierSchemaVersionIsAccepted();
};

void DatabaseRelocationServiceTests::candidateInspectionEnforcesVolumeAndReservePolicy()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString source = directory.filePath(QStringLiteral("source.sqlite"));
  QFile file(source);
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write(QByteArray(1024, 'x')), qint64{1024});
  file.close();

  auto request = requestFor(source, directory.path());
  auto accepted = dedup::DatabaseRelocationService::inspectDestination(request);
  QVERIFY2(accepted.acceptable, qPrintable(accepted.errorMessage));

  request.hooks.volumeProbe = [](const QString&) {
    return acceptableVolume(QStringLiteral("exFAT"));
  };
  auto exFat = dedup::DatabaseRelocationService::inspectDestination(request);
  QVERIFY2(exFat.acceptable, qPrintable(exFat.errorMessage));
  QVERIFY(exFat.warningMessage.contains(QStringLiteral("exFAT")));

  request.hooks.volumeProbe = [](const QString&) {
    return acceptableVolume(QStringLiteral("ReFS"));
  };
  auto refs = dedup::DatabaseRelocationService::inspectDestination(request);
  QVERIFY2(refs.acceptable, qPrintable(refs.errorMessage));
  QVERIFY(refs.warningMessage.isEmpty());

  request.hooks.volumeProbe = [](const QString&) {
    auto volume = acceptableVolume(QStringLiteral("NTFS"));
    volume.localFixed = false;
    return volume;
  };
  QVERIFY(!dedup::DatabaseRelocationService::inspectDestination(request).acceptable);

  request.hooks.volumeProbe = [](const QString&) {
    auto volume = acceptableVolume(QStringLiteral("NTFS"));
    volume.bytesAvailable = 10;
    return volume;
  };
  request.operatingReserveBytes = 20;
  QVERIFY(!dedup::DatabaseRelocationService::inspectDestination(request).acceptable);
}

void DatabaseRelocationServiceTests::hostilePageBudgetIsRejectedBeforeVolumeProbe()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString source = directory.filePath(QStringLiteral("hostile.sqlite"));
  QByteArray header(100, '\0');
  std::memcpy(header.data(), "SQLite format 3\0", 16);
  header[16] = 0x10;
  header[17] = 0x00;
  const quint32 pages = static_cast<quint32>(
    dedup::DatabaseRelocationService::kMaximumDatabasePages + 1);
  header[28] = static_cast<char>((pages >> 24U) & 0xffU);
  header[29] = static_cast<char>((pages >> 16U) & 0xffU);
  header[30] = static_cast<char>((pages >> 8U) & 0xffU);
  header[31] = static_cast<char>(pages & 0xffU);
  QFile file(source);
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write(header), qint64{100});
  file.close();

  auto request = requestFor(source, directory.path());
  bool volumeProbed = false;
  request.hooks.volumeProbe = [&volumeProbed](const QString&) {
    volumeProbed = true;
    return acceptableVolume(QStringLiteral("NTFS"));
  };
  const auto inspection = dedup::DatabaseRelocationService::inspectDestination(request);
  QVERIFY(!inspection.acceptable);
  QVERIFY(inspection.errorMessage.contains(QStringLiteral("page"), Qt::CaseInsensitive));
  QVERIFY(!volumeProbed);
}

void DatabaseRelocationServiceTests::oversizedEstimateIsRejectedBeforeVolumeProbe()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString source = directory.filePath(QStringLiteral("source.sqlite"));
  QFile file(source);
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write(QByteArray(32, 'x')), qint64{32});
  file.close();

  auto request = requestFor(source, directory.path());
  request.estimatedSnapshotBytes =
    dedup::DatabaseRelocationService::kMaximumDatabaseBytes + 1;
  bool volumeProbed = false;
  request.hooks.volumeProbe = [&volumeProbed](const QString&) {
    volumeProbed = true;
    return acceptableVolume(QStringLiteral("NTFS"));
  };
  const auto inspection = dedup::DatabaseRelocationService::inspectDestination(request);
  QVERIFY(!inspection.acceptable);
  QVERIFY(inspection.errorMessage.contains(QStringLiteral("limit"), Qt::CaseInsensitive));
  QVERIFY(!volumeProbed);
}

void DatabaseRelocationServiceTests::existingCandidateEnforcesVolumePolicy()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString databasePath = directory.filePath(QStringLiteral("dedup_cache_safe.sqlite"));
  QFile file(databasePath);
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write(QByteArray(32, 'x')), qint64{32});
  file.close();

  dedup::DatabaseRelocationService::Hooks hooks;
  hooks.volumeProbe = [](const QString&) {
    return acceptableVolume(QStringLiteral("ReFS"));
  };
  hooks.writeProbe = [](const QString&, QString*) { return true; };
  const auto accepted =
    dedup::DatabaseRelocationService::inspectExistingDestination(databasePath, hooks);
  QVERIFY2(accepted.acceptable, qPrintable(accepted.errorMessage));

  hooks.volumeProbe = [](const QString&) {
    auto volume = acceptableVolume(QStringLiteral("NTFS"));
    volume.localFixed = false;
    return volume;
  };
  QVERIFY(
    !dedup::DatabaseRelocationService::inspectExistingDestination(databasePath, hooks).acceptable);
}

void DatabaseRelocationServiceTests::sourceFootprintIncludesSqliteSidecars()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString source = directory.filePath(QStringLiteral("source.sqlite"));
  const QStringList paths{
    source,
    source + QStringLiteral("-wal"),
    source + QStringLiteral("-shm"),
    source + QStringLiteral("-journal"),
  };
  const QList<qint64> sizes{1024, 257, 13, 4096};
  qint64 expected = 0;
  for (qsizetype index = 0; index < paths.size(); ++index)
  {
    QFile file(paths.at(index));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(QByteArray(static_cast<qsizetype>(sizes.at(index)), 'x')), sizes.at(index));
    file.close();
    expected += sizes.at(index);
  }

  const auto footprint =
    dedup::DatabaseRelocationService::databaseFootprintBytesForAdmission(source);
  QVERIFY(footprint.has_value());
  QCOMPARE(*footprint, expected);

  auto request = requestFor(source, directory.path());
  request.operatingReserveBytes = 77;
  const auto inspection = dedup::DatabaseRelocationService::inspectDestination(request);
  QVERIFY2(inspection.acceptable, qPrintable(inspection.errorMessage));
  QCOMPARE(inspection.sourceBytes, expected);
  QCOMPARE(inspection.requiredBytes, expected + 77);
}

void DatabaseRelocationServiceTests::sourceFootprintRejectsNonRegularSidecar()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString source = directory.filePath(QStringLiteral("source.sqlite"));
  QFile file(source);
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write(QByteArray(1024, 'x')), qint64{1024});
  file.close();
  QVERIFY(QDir().mkdir(source + QStringLiteral("-shm")));

  const auto footprint =
    dedup::DatabaseRelocationService::databaseFootprintBytesForAdmission(source);
  QVERIFY(!footprint.has_value());

  const auto inspection =
    dedup::DatabaseRelocationService::inspectDestination(requestFor(source, directory.path()));
  QVERIFY(!inspection.acceptable);
  QVERIFY(inspection.errorMessage.contains(QStringLiteral("footprint"), Qt::CaseInsensitive));
}

void DatabaseRelocationServiceTests::sourceSidecarsFailClosed()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString source = directory.filePath(QStringLiteral("source.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(source, &error), qPrintable(error));
  QFile sidecar(source + QStringLiteral("-wal"));
  QVERIFY(sidecar.open(QIODevice::WriteOnly));
  sidecar.close();

  dedup::DatabaseRelocationService::PrepareRequest request;
  request.destination = requestFor(source, directory.path());
  auto prepared = dedup::DatabaseRelocationService::prepare(request);
  QVERIFY(!prepared.prepared);
  QVERIFY(prepared.errorMessage.contains(QStringLiteral("sidecar")));
  QVERIFY(QFileInfo::exists(source));
}

void DatabaseRelocationServiceTests::existingSnapshotCopiesAndPublishesWithoutChangingSource()
{
  QTemporaryDir sourceDirectory;
  QTemporaryDir destinationDirectory;
  QVERIFY(sourceDirectory.isValid());
  QVERIFY(destinationDirectory.isValid());
  const QString source = sourceDirectory.filePath(QStringLiteral("source.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(source, &error), qPrintable(error));
  QFile sourceFile(source);
  QVERIFY(sourceFile.open(QIODevice::ReadOnly));
  const QByteArray sourceHash =
    QCryptographicHash::hash(sourceFile.readAll(), QCryptographicHash::Sha256);
  sourceFile.close();

  dedup::DatabaseRelocationService::PrepareRequest request;
  request.destination = requestFor(source, destinationDirectory.path());
  auto prepared = dedup::DatabaseRelocationService::prepare(request);
  QVERIFY2(prepared.prepared, qPrintable(prepared.errorMessage));
  QCOMPARE(prepared.validation.rowCounts.value(QStringLiteral("files")), qint64{1});
  QCOMPARE(prepared.validation.rowCounts.value(QStringLiteral("trash_items")), qint64{1});
  QVERIFY(QFileInfo::exists(source));

  const auto published = dedup::DatabaseRelocationService::publish(&prepared);
  QVERIFY2(published.published, qPrintable(published.errorMessage));
  QVERIFY(QFileInfo::exists(source));
  QVERIFY(QFileInfo::exists(published.destinationDatabasePath));
  for (const QString& sidecar :
       dedup::DatabaseRelocationService::sqliteSidecarPaths(published.destinationDatabasePath))
  {
    QVERIFY(!QFileInfo::exists(sidecar));
  }
  QVERIFY(sourceFile.open(QIODevice::ReadOnly));
  QCOMPARE(QCryptographicHash::hash(sourceFile.readAll(), QCryptographicHash::Sha256), sourceHash);
}

void DatabaseRelocationServiceTests::existingSnapshotRejectsSameSizedTemporaryContentSubstitution()
{
  QTemporaryDir sourceDirectory;
  QTemporaryDir destinationDirectory;
  QVERIFY(sourceDirectory.isValid());
  QVERIFY(destinationDirectory.isValid());
  const QString source = sourceDirectory.filePath(QStringLiteral("source.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(source, &error), qPrintable(error));

  dedup::DatabaseRelocationService::PrepareRequest request;
  request.destination = requestFor(source, destinationDirectory.path());
  request.destination.hooks.copyFile = [](const QString& sourcePath,
                                          const QString& destinationPath,
                                          const std::atomic_bool*,
                                          const std::function<void(qint64, qint64, const QString&)>&,
                                          QString* errorMessage) {
    if (!QFile::copy(sourcePath, destinationPath))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral("copy failed");
      }
      return false;
    }
    QFile replacement(destinationPath);
    if (!replacement.open(QIODevice::ReadWrite) || !replacement.seek(100))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral("replacement open failed");
      }
      return false;
    }
    const char changed = 'X';
    if (replacement.write(&changed, 1) != 1)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral("replacement write failed");
      }
      return false;
    }
    replacement.close();
    return true;
  };

  const auto prepared = dedup::DatabaseRelocationService::prepare(request);
  QVERIFY(!prepared.prepared);
  QVERIFY(prepared.errorMessage.contains(QStringLiteral("source snapshot")));
  QVERIFY(QFileInfo::exists(source));
}

void DatabaseRelocationServiceTests::publishRejectsPreparedFileAndParentIdentitySubstitution()
{
  QTemporaryDir sourceDirectory;
  QTemporaryDir destinationRoot;
  QVERIFY(sourceDirectory.isValid());
  QVERIFY(destinationRoot.isValid());
  const QString source = sourceDirectory.filePath(QStringLiteral("source.sqlite"));
  const QString destinationDirectory =
    destinationRoot.filePath(QStringLiteral("selected-database-directory"));
  QVERIFY(QDir().mkpath(destinationDirectory));
  QString error;
  QVERIFY2(createCurrentFixture(source, &error), qPrintable(error));

  dedup::DatabaseRelocationService::PrepareRequest request;
  request.destination = requestFor(source, destinationDirectory);
  auto prepared = dedup::DatabaseRelocationService::prepare(request);
  QVERIFY2(prepared.prepared, qPrintable(prepared.errorMessage));
  QVERIFY(prepared.sourceDatabaseIdentity.has_value());
  QVERIFY(prepared.sourceParentIdentity.has_value());
  QVERIFY(prepared.destinationParentIdentity.has_value());
  QVERIFY(prepared.preparedDatabaseIdentity.has_value());

  const QString displacedTemporary = prepared.temporaryDatabasePath + QStringLiteral(".original");
  QVERIFY(QFile::rename(prepared.temporaryDatabasePath, displacedTemporary));
  QVERIFY(QFile::copy(displacedTemporary, prepared.temporaryDatabasePath));
  const auto substitutedFile = dedup::DatabaseRelocationService::publish(&prepared);
  QVERIFY(!substitutedFile.published);
  QVERIFY(
    substitutedFile.errorMessage.contains(QStringLiteral("prepared database"))
    && substitutedFile.errorMessage.contains(QStringLiteral("different physical object")));
  QVERIFY(!QFileInfo::exists(prepared.destinationDatabasePath));

  QVERIFY(QFile::remove(prepared.temporaryDatabasePath));
  QVERIFY(QFile::rename(displacedTemporary, prepared.temporaryDatabasePath));
  const QString displacedDirectory =
    destinationRoot.filePath(QStringLiteral("displaced-database-directory"));
  QVERIFY(QDir().rename(destinationDirectory, displacedDirectory));
  QVERIFY(QDir().mkpath(destinationDirectory));
  const QString displacedPrepared =
    QDir(displacedDirectory).filePath(QFileInfo(prepared.temporaryDatabasePath).fileName());
  QVERIFY(QFile::copy(displacedPrepared, prepared.temporaryDatabasePath));
  const auto substitutedParent = dedup::DatabaseRelocationService::publish(&prepared);
  QVERIFY(!substitutedParent.published);
  QVERIFY(
    substitutedParent.errorMessage.contains(QStringLiteral("destination parent directory"))
    && substitutedParent.errorMessage.contains(QStringLiteral("different physical object")));
  QVERIFY(!QFileInfo::exists(prepared.destinationDatabasePath));
  QVERIFY(QFileInfo::exists(source));
}

void DatabaseRelocationServiceTests::cancellationRemovesDestinationTemporaryState()
{
  QTemporaryDir sourceDirectory;
  QTemporaryDir destinationDirectory;
  QVERIFY(sourceDirectory.isValid());
  QVERIFY(destinationDirectory.isValid());
  const QString source = sourceDirectory.filePath(QStringLiteral("source.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(source, &error), qPrintable(error));
  std::atomic_bool cancelled{false};

  dedup::DatabaseRelocationService::PrepareRequest request;
  request.destination = requestFor(source, destinationDirectory.path());
  request.cancellationToken = &cancelled;
  request.destination.hooks.copyFile = [&cancelled](
                                         const QString&,
                                         const QString& destination,
                                         const std::atomic_bool*,
                                         const std::function<void(qint64, qint64, const QString&)>&,
                                         QString* errorMessage) {
    QFile partial(destination);
    if (!partial.open(QIODevice::WriteOnly))
    {
      return false;
    }
    static_cast<void>(partial.write("partial"));
    partial.close();
    cancelled.store(true, std::memory_order_release);
    *errorMessage = QStringLiteral("Database relocation was cancelled.");
    return false;
  };
  const auto prepared = dedup::DatabaseRelocationService::prepare(request);
  QVERIFY(prepared.cancelled);
  QVERIFY(!prepared.prepared);
  QCOMPARE(
    QDir(destinationDirectory.path())
      .entryList({QStringLiteral("*relocation-*.tmp")}, QDir::Files | QDir::Hidden),
    QStringList{});
}

void DatabaseRelocationServiceTests::freshV8PreservesTrashAndDetachesConfiguration()
{
  QTemporaryDir sourceDirectory;
  QTemporaryDir destinationDirectory;
  QVERIFY(sourceDirectory.isValid());
  QVERIFY(destinationDirectory.isValid());
  const QString source = sourceDirectory.filePath(QStringLiteral("source.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(source, &error), qPrintable(error));

  dedup::DatabaseRelocationService::PrepareRequest request;
  request.destination = requestFor(source, destinationDirectory.path());
  request.mode = dedup::DatabaseRelocationService::PrepareMode::FreshPreservingTrash;
  auto prepared = dedup::DatabaseRelocationService::prepare(request);
  QVERIFY2(prepared.prepared, qPrintable(prepared.errorMessage));
  QCOMPARE(prepared.validation.schemaVersion, dedup::kCurrentDatabaseSchemaVersion);
  QCOMPARE(prepared.validation.rowCounts.value(QStringLiteral("trash_items")), qint64{1});
  QCOMPARE(prepared.validation.rowCounts.value(QStringLiteral("files")), qint64{0});

  const auto published = dedup::DatabaseRelocationService::publish(&prepared);
  QVERIFY2(published.published, qPrintable(published.errorMessage));
  QCOMPARE(
    scalar(
      published.destinationDatabasePath,
      QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' AND name IN "
        "('scopes','excluded_scopes','scope_preferences','scope_locator_exclusions')")),
    qint64{0});
  QCOMPARE(
    scalar(
      published.destinationDatabasePath,
      QStringLiteral("SELECT COUNT(*) FROM trash_items")),
    qint64{1});
}

void DatabaseRelocationServiceTests::validationRejectsCorruptInput()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString corrupt = directory.filePath(QStringLiteral("corrupt.sqlite"));
  QFile file(corrupt);
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write("not sqlite"), qint64{10});
  file.close();
  const auto validation = dedup::DatabaseRelocationService::validateDatabaseFile(corrupt);
  QVERIFY(!validation.valid);
}

void DatabaseRelocationServiceTests::rollbackRequiresExplicitConfirmation()
{
  QTemporaryDir sourceDirectory;
  QTemporaryDir destinationDirectory;
  QVERIFY(sourceDirectory.isValid());
  QVERIFY(destinationDirectory.isValid());
  const QString source = sourceDirectory.filePath(QStringLiteral("source.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(source, &error), qPrintable(error));

  dedup::DatabaseRelocationService::PrepareRequest request;
  request.destination = requestFor(source, destinationDirectory.path());
  auto prepared = dedup::DatabaseRelocationService::prepare(request);
  QVERIFY2(prepared.prepared, qPrintable(prepared.errorMessage));
  const auto published = dedup::DatabaseRelocationService::publish(&prepared);
  QVERIFY2(published.published, qPrintable(published.errorMessage));
  QVERIFY(!dedup::DatabaseRelocationService::rollbackPublishedDestination(
    published, dedup::DatabaseRelocationService::RollbackConfirmation::NotConfirmed, &error));
  QVERIFY(QFileInfo::exists(published.destinationDatabasePath));
  QVERIFY2(
    dedup::DatabaseRelocationService::rollbackPublishedDestination(
      published, dedup::DatabaseRelocationService::RollbackConfirmation::Confirmed, &error),
    qPrintable(error));
  QVERIFY(!QFileInfo::exists(published.destinationDatabasePath));
  QVERIFY(QFileInfo::exists(source));
}

void DatabaseRelocationServiceTests::rollbackRejectsDestinationIdentitySubstitution()
{
  QTemporaryDir sourceDirectory;
  QTemporaryDir destinationDirectory;
  QVERIFY(sourceDirectory.isValid());
  QVERIFY(destinationDirectory.isValid());
  const QString source = sourceDirectory.filePath(QStringLiteral("source.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(source, &error), qPrintable(error));

  dedup::DatabaseRelocationService::PrepareRequest request;
  request.destination = requestFor(source, destinationDirectory.path());
  auto prepared = dedup::DatabaseRelocationService::prepare(request);
  QVERIFY2(prepared.prepared, qPrintable(prepared.errorMessage));
  const auto published = dedup::DatabaseRelocationService::publish(&prepared);
  QVERIFY2(published.published, qPrintable(published.errorMessage));
  QVERIFY(published.destinationDatabaseIdentity.has_value());

  QVERIFY(QFile::remove(published.destinationDatabasePath));
  QFile replacement(published.destinationDatabasePath);
  QVERIFY(replacement.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  QVERIFY(replacement.write("replacement") == 11);
  replacement.close();

  error.clear();
  QVERIFY(!dedup::DatabaseRelocationService::rollbackPublishedDestination(
    published, dedup::DatabaseRelocationService::RollbackConfirmation::Confirmed, &error));
  QVERIFY(error.contains(QStringLiteral("manifest-authorized"), Qt::CaseInsensitive));
  QVERIFY(QFileInfo::exists(published.destinationDatabasePath));
}

void DatabaseRelocationServiceTests::publishReusesVerifiedPreparedSnapshotAndFailsClosedOnInPlaceTampering()
{
  QTemporaryDir sourceDirectory;
  QVERIFY(sourceDirectory.isValid());
  const QString source = sourceDirectory.filePath(QStringLiteral("source.sqlite"));
  QString error;
  QVERIFY2(createCurrentFixture(source, &error), qPrintable(error));

  // 1. Unmodified prepared snapshot publishes without re-running full DB scans.
  {
    QTemporaryDir destinationDirectory;
    QVERIFY(destinationDirectory.isValid());
    dedup::DatabaseRelocationService::PrepareRequest request;
    request.destination = requestFor(source, destinationDirectory.path());
    auto prepared = dedup::DatabaseRelocationService::prepare(request);
    QVERIFY2(prepared.prepared, qPrintable(prepared.errorMessage));
    QVERIFY(prepared.verifiedPreparedSnapshot.has_value());
    QVERIFY(prepared.verifiedPreparedSnapshot->deleteJournalMode);
    QVERIFY(prepared.verifiedPreparedSnapshot->trashJournalSchemaReady);

    const auto published = dedup::DatabaseRelocationService::publish(&prepared);
    QVERIFY2(published.published, qPrintable(published.errorMessage));
    QCOMPARE(published.fullValidationCount, 0);
    QVERIFY(published.validation.valid);
    QCOMPARE(published.validation.schemaVersion, dedup::kCurrentDatabaseSchemaVersion);
    QCOMPARE(published.validation.rowCounts.value(QStringLiteral("files")), qint64{1});
    QCOMPARE(published.validation.rowCounts.value(QStringLiteral("trash_items")), qint64{1});
  }

  // 2. Reconstructed relocation without a cached snapshot runs pre-rename once
  //    and skips the redundant post-rename full scan after handle rename.
  {
    QTemporaryDir destinationDirectory;
    QVERIFY(destinationDirectory.isValid());
    dedup::DatabaseRelocationService::PrepareRequest request;
    request.destination = requestFor(source, destinationDirectory.path());
    auto prepared = dedup::DatabaseRelocationService::prepare(request);
    QVERIFY2(prepared.prepared, qPrintable(prepared.errorMessage));
    prepared.verifiedPreparedSnapshot.reset();
    prepared.validation = {};

    const auto published = dedup::DatabaseRelocationService::publish(&prepared);
    QVERIFY2(published.published, qPrintable(published.errorMessage));
    QCOMPARE(published.fullValidationCount, 1);
    QVERIFY(published.validation.valid);
    QCOMPARE(published.validation.rowCounts.value(QStringLiteral("files")), qint64{1});
  }

  // 3. In-place tampering between prepare() and publish() invalidates the cached
  //    snapshot, forces full validation, and fails closed without publishing.
  {
    QTemporaryDir destinationDirectory;
    QVERIFY(destinationDirectory.isValid());
    dedup::DatabaseRelocationService::PrepareRequest request;
    request.destination = requestFor(source, destinationDirectory.path());
    auto prepared = dedup::DatabaseRelocationService::prepare(request);
    QVERIFY2(prepared.prepared, qPrintable(prepared.errorMessage));
    QVERIFY(prepared.verifiedPreparedSnapshot.has_value());

    // Advance Windows clock tick so NTFS ChangeTime reflects the same-size overwrite.
    QTest::qSleep(20);
    QFile tampered(prepared.temporaryDatabasePath);
    QVERIFY(tampered.open(QIODevice::ReadWrite));
    QVERIFY(tampered.size() >= 4096);
    QVERIFY(tampered.seek(100));
    QCOMPARE(tampered.write(QByteArray(256, '\xFF')), qint64{256});
    QVERIFY(tampered.flush());
    tampered.close();

    const auto published = dedup::DatabaseRelocationService::publish(&prepared);
    QVERIFY(!published.published);
    QCOMPARE(published.fullValidationCount, 1);
    QVERIFY(!QFileInfo::exists(prepared.destinationDatabasePath));
  }

  // 4. An unexpected SQLite sidecar appearing between prepare() and publish()
  //    forces fallback to full validation instead of trusting the cached snapshot.
  {
    QTemporaryDir destinationDirectory;
    QVERIFY(destinationDirectory.isValid());
    dedup::DatabaseRelocationService::PrepareRequest request;
    request.destination = requestFor(source, destinationDirectory.path());
    auto prepared = dedup::DatabaseRelocationService::prepare(request);
    QVERIFY2(prepared.prepared, qPrintable(prepared.errorMessage));

    QFile strayWal(prepared.temporaryDatabasePath + QStringLiteral("-wal"));
    QVERIFY(strayWal.open(QIODevice::WriteOnly));
    strayWal.close();

    const auto published = dedup::DatabaseRelocationService::publish(&prepared);
    QVERIFY2(published.published, qPrintable(published.errorMessage));
    QVERIFY(published.fullValidationCount >= 1);
    for (const QString& sidecar :
         dedup::DatabaseRelocationService::sqliteSidecarPaths(published.destinationDatabasePath))
    {
      QVERIFY(!QFileInfo::exists(sidecar));
    }
  }
}

void DatabaseRelocationServiceTests::compatibilityGuardFromEarlierSchemaVersionIsAccepted()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const auto accepts = [&](const int version, QString* error) {
    // Relocation writes the same file: one empty page stamped with the schema version.
    const QString path = directory.filePath(QStringLiteral("guard-%1.sqlite").arg(version));
    {
      ScopedDatabase guard(path);
      if (!guard.database.open()
          || !execute(guard.database, QStringLiteral("PRAGMA user_version=%1").arg(version), error))
      {
        return false;
      }
    }
    const auto identity = dedup::DatabaseStorageManifest::capturePhysicalIdentity(path, false);
    return identity.has_value()
           && dedup::DatabaseRelocationService::validateCompatibilityGuard(path, *identity, error);
  };

  for (int version = dedup::kCurrentDatabaseSchemaVersion; version >= 1; --version)
  {
    QString error;
    QVERIFY2(
      accepts(version, &error), qPrintable(QStringLiteral("v%1: %2").arg(version).arg(error)));
  }
  QString error;
  QVERIFY(!accepts(dedup::kCurrentDatabaseSchemaVersion + 1, &error));
}

QTEST_GUILESS_MAIN(DatabaseRelocationServiceTests)

#include "DatabaseRelocationServiceTests.moc"
