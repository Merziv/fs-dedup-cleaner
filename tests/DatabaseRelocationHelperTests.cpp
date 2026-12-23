#include "DatabaseRelocationHelperClient.h"
#include "DatabaseRelocationHelperProtocol.h"
#include "DatabaseSchema.h"
#include "TrashJournal.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QProcess>
#include <QtCore/QScopeGuard>
#include <QtCore/QTemporaryDir>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtTest/QTest>
#include <atomic>
#include <chrono>
#include <thread>

#include <QtCore/qt_windows.h>

namespace {

QString operationId()
{
  return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QString temporaryPathFor(const QString& destination)
{
  return destination + QStringLiteral(".relocation-%1.tmp").arg(operationId());
}

QString helperPath()
{
  return QDir(QCoreApplication::applicationDirPath())
    .filePath(QStringLiteral("fs_dedup_database_relocation_helper.exe"));
}

QString hangingHelperPath()
{
  return QDir(QCoreApplication::applicationDirPath())
    .filePath(QStringLiteral("fs_dedup_database_relocation_helper_hang.exe"));
}

bool createSourceDatabase(const QString& path, QString* errorMessage)
{
  const QString connection =
    QStringLiteral("helper_fixture_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  bool success = false;
  {
    QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
    database.setDatabaseName(path);
    if (!database.open())
    {
      *errorMessage = database.lastError().text();
    }
    else if (!dedup::initializeEmptyDatabaseSchema(database, errorMessage))
    {
    }
    else
    {
      const auto journal = TrashJournal::ensureSchema(database);
      if (!journal)
      {
        *errorMessage = journal.error().message;
      }
      else
      {
        QSqlQuery scope(database);
        success =
          scope.exec(QStringLiteral("INSERT INTO scan_runs(started_ms, media_mode) VALUES (1, 0)"));
        if (!success)
        {
          *errorMessage = scope.lastError().text();
        }
      }
      if (success)
      {
        QSqlQuery journalMode(database);
        success = journalMode.exec(QStringLiteral("PRAGMA journal_mode=DELETE"));
        if (!success)
        {
          *errorMessage = journalMode.lastError().text();
        }
      }
      database.close();
    }
  }
  QSqlDatabase::removeDatabase(connection);
  return success;
}

QByteArray fileDigest(const QString& path)
{
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly))
  {
    return {};
  }
  QCryptographicHash hash(QCryptographicHash::Sha256);
  if (!hash.addData(&file))
  {
    return {};
  }
  return hash.result();
}

struct ProcessResult
{
  bool started = false;
  bool finished = false;
  int exitCode = -1;
  QByteArray stderrBytes;
  QList<dedup::DatabaseRelocationHelperEvent> events;
};

ProcessResult runHelper(const QByteArray& request)
{
  ProcessResult result;
  QProcess process;
  process.setProgram(helperPath());
  process.setArguments({QStringLiteral("--stdio-single-operation")});
  process.setProcessChannelMode(QProcess::SeparateChannels);
  process.start();
  result.started = process.waitForStarted(5000);
  if (!result.started)
  {
    result.stderrBytes = process.errorString().toUtf8();
    return result;
  }
  if (process.write(request) != request.size())
  {
    result.stderrBytes = process.errorString().toUtf8();
    process.kill();
    static_cast<void>(process.waitForFinished(5000));
    return result;
  }
  process.closeWriteChannel();
  result.finished = process.waitForFinished(60000);
  if (!result.finished)
  {
    process.kill();
    static_cast<void>(process.waitForFinished(5000));
  }
  result.exitCode = process.exitCode();
  result.stderrBytes = process.readAllStandardError();
  for (const QByteArray& line : process.readAllStandardOutput().split('\n'))
  {
    if (line.trimmed().isEmpty())
    {
      continue;
    }
    auto event = dedup::decodeDatabaseRelocationHelperEvent(line);
    if (event)
    {
      result.events.push_back(*event);
    }
  }
  return result;
}

dedup::DatabaseRelocationHelperRequest requestFor(
  const dedup::DatabaseRelocationHelperOperation operation,
  const QString& source,
  const QString& temporary,
  const QString& destination)
{
  dedup::DatabaseRelocationHelperRequest request;
  request.operation = operation;
  request.sourceDatabasePath = source;
  request.temporaryDatabasePath = temporary;
  request.destinationDatabasePath = destination;
  request.operatingReserveBytes = 1;
  request.estimatedSnapshotBytes = QFileInfo(source).size();
  return request;
}

}  // namespace

class DatabaseRelocationHelperTests final : public QObject
{
  Q_OBJECT

private slots:
  void protocolRoundTripPreservesExactIntegers()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).filePath(QStringLiteral("source.sqlite"));
    const QString destination = QDir(directory.path()).filePath(QStringLiteral("target.sqlite"));
    const QString temporary = temporaryPathFor(destination);
    auto request = requestFor(
      dedup::DatabaseRelocationHelperOperation::Prepare, source, temporary, destination);
    request.operatingReserveBytes = 9'007'199'254'740'993LL;
    request.estimatedSnapshotBytes = 8'765'432'109'876'543LL;
    auto encoded = dedup::encodeDatabaseRelocationHelperRequest(request);
    const QByteArray encodeError = encoded ? QByteArray{} : encoded.error().toUtf8();
    QVERIFY2(encoded.has_value(), encodeError.constData());
    const QJsonObject encodedObject = QJsonDocument::fromJson(*encoded).object();
    QCOMPARE(
      encodedObject.value(QStringLiteral("version")).toInt(),
      dedup::kDatabaseRelocationHelperProtocolVersion);
    QVERIFY(encodedObject.value(QStringLiteral("resourceBudget")).isObject());
    auto decoded = dedup::decodeDatabaseRelocationHelperRequest(*encoded);
    const QByteArray decodeError = decoded ? QByteArray{} : decoded.error().toUtf8();
    QVERIFY2(decoded.has_value(), decodeError.constData());
    QCOMPARE(decoded->operatingReserveBytes, request.operatingReserveBytes);
    QCOMPARE(decoded->estimatedSnapshotBytes, request.estimatedSnapshotBytes);
    QCOMPARE(decoded->temporaryDatabasePath, QDir::cleanPath(temporary));
    QCOMPARE(
      decoded->resourceBudget.maximumDatabaseBytes,
      dedup::kDatabaseRelocationHelperMaxDatabaseBytes);
    QCOMPARE(decoded->resourceBudget.processLimit, qint64{1});

    request.mode = dedup::DatabaseRelocationService::PrepareMode::FreshPreservingTrash;
    const auto cacheOnlyEncoded = dedup::encodeDatabaseRelocationHelperRequest(request);
    QVERIFY(cacheOnlyEncoded.has_value());
    const auto cacheOnlyDecoded =
      dedup::decodeDatabaseRelocationHelperRequest(*cacheOnlyEncoded);
    QVERIFY(cacheOnlyDecoded.has_value());
    QCOMPARE(
      cacheOnlyDecoded->mode,
      dedup::DatabaseRelocationService::PrepareMode::FreshPreservingTrash);
    request.mode = dedup::DatabaseRelocationService::PrepareMode::ExistingDatabaseSnapshot;

    dedup::DatabaseStoragePhysicalIdentity authorizedIdentity;
    authorizedIdentity.volumeSerial = 0x1234;
    authorizedIdentity.fileId = QByteArray(16, '\x01');
    request.identityAuthorization.sourceDatabaseIdentity = authorizedIdentity;
    request.identityAuthorization.temporaryDatabaseIdentity = authorizedIdentity;
    auto authorizedEncoded = dedup::encodeDatabaseRelocationHelperRequest(request);
    QVERIFY(authorizedEncoded.has_value());
    auto authorizedDecoded =
      dedup::decodeDatabaseRelocationHelperRequest(*authorizedEncoded);
    QVERIFY(authorizedDecoded.has_value());
    QVERIFY(authorizedDecoded->identityAuthorization.sourceDatabaseIdentity.has_value());
    QCOMPARE(
      authorizedDecoded->identityAuthorization.sourceDatabaseIdentity->fileId,
      authorizedIdentity.fileId);
    QVERIFY(authorizedDecoded->identityAuthorization.temporaryDatabaseIdentity.has_value());

    dedup::DatabaseRelocationHelperEvent resourceLimited;
    resourceLimited.type = dedup::DatabaseRelocationHelperEventType::Result;
    resourceLimited.resourceLimited = true;
    resourceLimited.exceededLimit = QStringLiteral("helper memory");
    resourceLimited.errorMessage = QStringLiteral("Memory policy exceeded.");
    const auto encodedEvent = dedup::encodeDatabaseRelocationHelperEvent(resourceLimited);
    QVERIFY(encodedEvent.has_value());
    const auto decodedEvent = dedup::decodeDatabaseRelocationHelperEvent(*encodedEvent);
    QVERIFY(decodedEvent.has_value());
    QVERIFY(decodedEvent->resourceLimited);
    QCOMPARE(decodedEvent->exceededLimit, QStringLiteral("helper memory"));
  }

  void protocolRejectsUnknownFieldsAndSourceAlias()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).filePath(QStringLiteral("source.sqlite"));
    const QString destination = QDir(directory.path()).filePath(QStringLiteral("target.sqlite"));
    const QString temporary = temporaryPathFor(destination);
    auto request = requestFor(
      dedup::DatabaseRelocationHelperOperation::Prepare, source, temporary, destination);
    auto encoded = dedup::encodeDatabaseRelocationHelperRequest(request);
    QVERIFY(encoded.has_value());
    QJsonObject object = QJsonDocument::fromJson(*encoded).object();
    object.insert(QStringLiteral("deleteSource"), true);
    QVERIFY(
      !dedup::decodeDatabaseRelocationHelperRequest(
         QJsonDocument(object).toJson(QJsonDocument::Compact))
         .has_value());

    object = QJsonDocument::fromJson(*encoded).object();
    QJsonObject budget = object.value(QStringLiteral("resourceBudget")).toObject();
    budget.insert(QStringLiteral("processLimit"), QStringLiteral("2"));
    object.insert(QStringLiteral("resourceBudget"), budget);
    QVERIFY(
      !dedup::decodeDatabaseRelocationHelperRequest(
         QJsonDocument(object).toJson(QJsonDocument::Compact))
         .has_value());

    request.temporaryDatabasePath = source;
    QVERIFY(!dedup::encodeDatabaseRelocationHelperRequest(request).has_value());
  }

  void sourceOnlyResourceOperationsRoundTripAndRun()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).filePath(QStringLiteral("source.sqlite"));
    QString fixtureError;
    QVERIFY2(createSourceDatabase(source, &fixtureError), qPrintable(fixtureError));

    dedup::DatabaseRelocationHelperRequest estimateRequest;
    estimateRequest.operation = dedup::DatabaseRelocationHelperOperation::EstimateFreshSize;
    estimateRequest.sourceDatabasePath = source;
    auto encodedEstimate = dedup::encodeDatabaseRelocationHelperRequest(estimateRequest);
    QVERIFY2(
      encodedEstimate.has_value(),
      encodedEstimate ? "" : qPrintable(encodedEstimate.error()));
    const auto decodedEstimate =
      dedup::decodeDatabaseRelocationHelperRequest(*encodedEstimate);
    QVERIFY(decodedEstimate.has_value());
    QCOMPARE(
      decodedEstimate->operation,
      dedup::DatabaseRelocationHelperOperation::EstimateFreshSize);
    QVERIFY(decodedEstimate->destinationDatabasePath.isEmpty());
    QVERIFY(decodedEstimate->temporaryDatabasePath.isEmpty());

    dedup::DatabaseRelocationHelperClient client;
    const auto estimate = client.run(estimateRequest);
    QVERIFY2(estimate.success, qPrintable(estimate.errorMessage));
    QVERIFY(estimate.finalEvent.has_value());
    QVERIFY(estimate.finalEvent->estimatedSnapshotBytes >= 0);

    dedup::DatabaseRelocationHelperRequest checkpointRequest;
    checkpointRequest.operation = dedup::DatabaseRelocationHelperOperation::Checkpoint;
    checkpointRequest.sourceDatabasePath = source;
    const auto checkpoint = client.run(checkpointRequest);
    QVERIFY2(checkpoint.success, qPrintable(checkpoint.errorMessage));
    QVERIFY(checkpoint.finalEvent.has_value());
    QVERIFY(checkpoint.finalEvent->success);
  }

  void malformedRequestFailsWithOneStructuredResult()
  {
    const ProcessResult result = runHelper(QByteArrayLiteral("{\"version\":1,\"unknown\":true}"));
    QVERIFY2(result.started, result.stderrBytes.constData());
    QVERIFY(result.finished);
    QCOMPARE(result.exitCode, 2);
    QCOMPARE(result.events.size(), 1);
    QCOMPARE(result.events.constFirst().type, dedup::DatabaseRelocationHelperEventType::Result);
    QVERIFY(!result.events.constFirst().success);
    QVERIFY(!result.events.constFirst().errorMessage.isEmpty());
  }

  void helperPreparesValidatesAndPublishesWithoutChangingSource()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).filePath(QStringLiteral("source.sqlite"));
    const QString destination = QDir(directory.path()).filePath(QStringLiteral("target.sqlite"));
    const QString temporary = temporaryPathFor(destination);
    QString fixtureError;
    QVERIFY2(createSourceDatabase(source, &fixtureError), qPrintable(fixtureError));
    const QByteArray sourceBefore = fileDigest(source);
    QVERIFY(!sourceBefore.isEmpty());

    auto prepareRequest = requestFor(
      dedup::DatabaseRelocationHelperOperation::Prepare, source, temporary, destination);
    auto encodedPrepare = dedup::encodeDatabaseRelocationHelperRequest(prepareRequest);
    const QByteArray encodePrepareError =
      encodedPrepare ? QByteArray{} : encodedPrepare.error().toUtf8();
    QVERIFY2(encodedPrepare.has_value(), encodePrepareError.constData());
    const ProcessResult prepare = runHelper(*encodedPrepare);
    QVERIFY2(prepare.started, prepare.stderrBytes.constData());
    QVERIFY2(prepare.finished, prepare.stderrBytes.constData());
    QCOMPARE(prepare.exitCode, 0);
    QVERIFY(!prepare.events.isEmpty());
    const auto prepared = prepare.events.constLast();
    QVERIFY2(prepared.success, qPrintable(prepared.errorMessage));
    QVERIFY(QFileInfo::exists(temporary));
    QVERIFY(!QFileInfo::exists(destination));
    QCOMPARE(fileDigest(source), sourceBefore);

    auto validateRequest = requestFor(
      dedup::DatabaseRelocationHelperOperation::ValidatePrepared,
      source,
      temporary,
      destination);
    auto encodedValidation = dedup::encodeDatabaseRelocationHelperRequest(validateRequest);
    QVERIFY(encodedValidation.has_value());
    const ProcessResult validation = runHelper(*encodedValidation);
    QVERIFY2(
      validation.exitCode == 0,
      validation.events.isEmpty() ? validation.stderrBytes.constData()
                                  : qPrintable(validation.events.constLast().errorMessage));
    QVERIFY(!validation.events.isEmpty());
    QVERIFY2(
      validation.events.constLast().success,
      qPrintable(validation.events.constLast().errorMessage));
    QCOMPARE(fileDigest(source), sourceBefore);

    auto publishRequest = requestFor(
      dedup::DatabaseRelocationHelperOperation::Publish, source, temporary, destination);
    auto encodedPublish = dedup::encodeDatabaseRelocationHelperRequest(publishRequest);
    QVERIFY(encodedPublish.has_value());
    const ProcessResult publish = runHelper(*encodedPublish);
    QVERIFY2(
      publish.exitCode == 0,
      publish.events.isEmpty() ? publish.stderrBytes.constData()
                               : qPrintable(publish.events.constLast().errorMessage));
    QVERIFY(!publish.events.isEmpty());
    QVERIFY2(
      publish.events.constLast().success,
      qPrintable(publish.events.constLast().errorMessage));
    QVERIFY(!QFileInfo::exists(temporary));
    QVERIFY(QFileInfo::exists(destination));
    QCOMPARE(fileDigest(source), sourceBefore);
    QCOMPARE(publish.events.constLast().rowCounts.value(QStringLiteral("scan_runs")), 1);
  }

  void helperRejectsPhysicalSourceAlias()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).filePath(QStringLiteral("source.sqlite"));
    const QString destination = QDir(directory.path()).filePath(QStringLiteral("target.sqlite"));
    const QString temporary = temporaryPathFor(destination);
    QString fixtureError;
    QVERIFY2(createSourceDatabase(source, &fixtureError), qPrintable(fixtureError));
    const QByteArray sourceBefore = fileDigest(source);
    QVERIFY(!sourceBefore.isEmpty());
    const QString nativeTemporary = QDir::toNativeSeparators(temporary);
    const QString nativeSource = QDir::toNativeSeparators(source);
    QVERIFY2(
      CreateHardLinkW(
        reinterpret_cast<LPCWSTR>(nativeTemporary.utf16()),
        reinterpret_cast<LPCWSTR>(nativeSource.utf16()),
        nullptr)
        != FALSE,
      qPrintable(QStringLiteral("CreateHardLinkW failed with %1").arg(GetLastError())));

    auto request = requestFor(
      dedup::DatabaseRelocationHelperOperation::ValidatePrepared,
      source,
      temporary,
      destination);
    auto encoded = dedup::encodeDatabaseRelocationHelperRequest(request);
    QVERIFY(encoded.has_value());
    const ProcessResult result = runHelper(*encoded);
    QCOMPARE(result.exitCode, 3);
    QVERIFY(!result.events.isEmpty());
    QVERIFY(!result.events.constLast().success);
    QVERIFY(result.events.constLast().errorMessage.contains(
      QStringLiteral("physical alias"), Qt::CaseInsensitive));
    QCOMPARE(fileDigest(source), sourceBefore);
    QVERIFY(!QFileInfo::exists(destination));
  }

  void helperRejectsManifestIdentitySubstitution()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).filePath(QStringLiteral("source.sqlite"));
    const QString destination = QDir(directory.path()).filePath(QStringLiteral("target.sqlite"));
    const QString temporary = temporaryPathFor(destination);
    QString fixtureError;
    QVERIFY2(createSourceDatabase(source, &fixtureError), qPrintable(fixtureError));

    auto prepareRequest = requestFor(
      dedup::DatabaseRelocationHelperOperation::Prepare, source, temporary, destination);
    auto encodedPrepare = dedup::encodeDatabaseRelocationHelperRequest(prepareRequest);
    QVERIFY(encodedPrepare.has_value());
    const ProcessResult prepare = runHelper(*encodedPrepare);
    QVERIFY2(!prepare.events.isEmpty(), prepare.stderrBytes.constData());
    QVERIFY2(
      prepare.events.constLast().success,
      qPrintable(prepare.events.constLast().errorMessage));
    QVERIFY(QFile::remove(temporary));
    QVERIFY(QFile::copy(source, temporary));
    auto publishRequest = requestFor(
      dedup::DatabaseRelocationHelperOperation::Publish, source, temporary, destination);
    dedup::DatabaseStoragePhysicalIdentity substitutedIdentity;
    substitutedIdentity.volumeSerial = 0x1234;
    substitutedIdentity.fileId = QByteArray(16, '\x7f');
    publishRequest.identityAuthorization.temporaryDatabaseIdentity = substitutedIdentity;
    auto encodedPublish = dedup::encodeDatabaseRelocationHelperRequest(publishRequest);
    QVERIFY(encodedPublish.has_value());
    const ProcessResult publish = runHelper(*encodedPublish);
    QCOMPARE(publish.exitCode, 3);
    QVERIFY(!publish.events.isEmpty());
    QVERIFY(!publish.events.constLast().success);
    QVERIFY(publish.events.constLast().errorMessage.contains(
      QStringLiteral("manifest-authorized"), Qt::CaseInsensitive));
    QVERIFY(!QFileInfo::exists(destination));
    QVERIFY(QFileInfo::exists(temporary));
  }

  void clientRunsOneHelperOperation()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).filePath(QStringLiteral("source.sqlite"));
    const QString destination = QDir(directory.path()).filePath(QStringLiteral("target.sqlite"));
    const QString temporary = temporaryPathFor(destination);
    QString fixtureError;
    QVERIFY2(createSourceDatabase(source, &fixtureError), qPrintable(fixtureError));
    const QByteArray sourceBefore = fileDigest(source);
    auto request = requestFor(
      dedup::DatabaseRelocationHelperOperation::Prepare, source, temporary, destination);

    dedup::DatabaseRelocationHelperClient client;
    int progressEvents = 0;
    const auto result = client.run(request, nullptr, [&](const auto& event) {
      QCOMPARE(event.type, dedup::DatabaseRelocationHelperEventType::Progress);
      ++progressEvents;
    });
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QCOMPARE(result.errorCode, dedup::DatabaseRelocationHelperClient::ErrorCode::None);
    QVERIFY(result.finalEvent.has_value());
    QVERIFY(result.finalEvent->success);
    QVERIFY(QFileInfo::exists(temporary));
    QVERIFY(!QFileInfo::exists(destination));
    QCOMPARE(fileDigest(source), sourceBefore);
    QVERIFY(progressEvents > 0);
  }

  void clientCancellationTerminatesHungHelper()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).filePath(QStringLiteral("source.sqlite"));
    const QString destination = QDir(directory.path()).filePath(QStringLiteral("target.sqlite"));
    const QString temporary = temporaryPathFor(destination);
    auto request = requestFor(
      dedup::DatabaseRelocationHelperOperation::Prepare, source, temporary, destination);

    dedup::DatabaseRelocationHelperClient::Options options;
    options.helperPath = hangingHelperPath();
    options.cancellationGraceMs = 50;
    dedup::DatabaseRelocationHelperClient client(options);
    std::atomic_bool cancellation = false;
    std::thread cancelThread([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      cancellation.store(true, std::memory_order_release);
    });
    QElapsedTimer timer;
    timer.start();
    const auto result = client.run(request, &cancellation);
    cancelThread.join();
    QVERIFY(result.cancelled);
    QCOMPARE(result.errorCode, dedup::DatabaseRelocationHelperClient::ErrorCode::Cancelled);
    QVERIFY(timer.elapsed() < 5000);
  }

  void clientTimeoutTerminatesHungHelperWithDistinctResult()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    dedup::DatabaseRelocationHelperRequest request;
    request.operation = dedup::DatabaseRelocationHelperOperation::ValidateExisting;
    request.destinationDatabasePath =
      QDir(directory.path()).filePath(QStringLiteral("existing.sqlite"));
    request.resourceBudget.validationWallTimeMs = 1000;
    request.resourceBudget.cancellationGraceMs = 50;

    dedup::DatabaseRelocationHelperClient::Options options;
    options.helperPath = hangingHelperPath();
    options.validationWallTimeoutMs = 1000;
    options.cancellationGraceMs = 50;
    dedup::DatabaseRelocationHelperClient client(options);
    QElapsedTimer timer;
    timer.start();
    const auto result = client.run(request);
    QVERIFY(!result.success);
    QVERIFY(result.helperFailed);
    QCOMPARE(result.errorCode, dedup::DatabaseRelocationHelperClient::ErrorCode::TimedOut);
    QCOMPARE(result.exceededLimit, QStringLiteral("wall time"));
    // The client must not wait forever after the deadline while killing a helper that ignores it.
    // The 50 ms test grace keeps this limit tight.
    QVERIFY2(timer.elapsed() < 2000, qPrintable(QString::number(timer.elapsed())));
  }

  void clientReportsHelperStoppedByCpuTimeLimit()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    dedup::DatabaseRelocationHelperRequest request;
    request.operation = dedup::DatabaseRelocationHelperOperation::ValidateExisting;
    request.destinationDatabasePath =
      QDir(directory.path()).filePath(QStringLiteral("existing.sqlite"));
    request.resourceBudget.validationCpuTimeMs = 1000;

    QVERIFY(qputenv("FSDC_FIXTURE_USE_CPU", "1"));
    const auto restoreEnvironment =
      qScopeGuard([]() { qunsetenv("FSDC_FIXTURE_USE_CPU"); });
    dedup::DatabaseRelocationHelperClient::Options options;
    options.helperPath = hangingHelperPath();
    options.validationWallTimeoutMs = 60'000;
    const auto result = dedup::DatabaseRelocationHelperClient(options).run(request);
    QVERIFY(!result.success);
    QVERIFY(result.helperFailed);
    QCOMPARE(result.errorCode, dedup::DatabaseRelocationHelperClient::ErrorCode::ResourceLimit);
    QCOMPARE(result.exceededLimit, QStringLiteral("process CPU time"));
  }

  void clientInspectsAnEmptyFolderWithoutASourceDatabase()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    dedup::DatabaseRelocationHelperRequest request;
    request.operation = dedup::DatabaseRelocationHelperOperation::InspectCandidate;
    request.destinationDatabasePath = directory.filePath(QStringLiteral("fresh.sqlite"));
    request.operatingReserveBytes = 4096;

    const auto accepted = dedup::DatabaseRelocationHelperClient().run(request);
    QVERIFY2(accepted.success, qPrintable(accepted.errorMessage));
    QVERIFY(!accepted.finalEvent->candidateExists);
    QCOMPARE(accepted.finalEvent->sourceBytes, qint64{0});
    QCOMPARE(accepted.finalEvent->requiredBytes, qint64{16 * 1024 * 1024 + 4096});

    // A named source that is gone stays an error: only the caller can decide to go on without it.
    request.sourceDatabasePath = directory.filePath(QStringLiteral("missing.sqlite"));
    QVERIFY(!dedup::DatabaseRelocationHelperClient().run(request).success);
  }

  void clientValidatesExistingDatabaseOutsideAuthoritativeSource()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString source = QDir(directory.path()).filePath(QStringLiteral("source.sqlite"));
    const QString existing = QDir(directory.path()).filePath(QStringLiteral("existing.sqlite"));
    QString fixtureError;
    QVERIFY2(createSourceDatabase(source, &fixtureError), qPrintable(fixtureError));
    QVERIFY(QFile::copy(source, existing));
    const QByteArray sourceBefore = fileDigest(source);

    dedup::DatabaseRelocationHelperRequest request;
    request.operation = dedup::DatabaseRelocationHelperOperation::ValidateExisting;
    request.sourceDatabasePath = source;
    request.destinationDatabasePath = existing;
    request.temporaryDatabasePath.clear();
    dedup::DatabaseRelocationHelperClient client;
    const auto result = client.run(request);
    QVERIFY2(result.success, qPrintable(result.errorMessage));
    QVERIFY(result.finalEvent.has_value());
    QCOMPARE(result.finalEvent->schemaVersion, dedup::kCurrentDatabaseSchemaVersion);
    QCOMPARE(result.finalEvent->rowCounts.value(QStringLiteral("scopes")), 0);
    QCOMPARE(fileDigest(source), sourceBefore);
  }
};

QTEST_GUILESS_MAIN(DatabaseRelocationHelperTests)

#include "DatabaseRelocationHelperTests.moc"
