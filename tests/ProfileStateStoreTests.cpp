#include "ProfileStateStore.h"

#include "IntrinsicPathPolicy.h"

#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtCore/QUuid>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtTest/QTest>

#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace {

class ScopedDatabase final
{
public:
  explicit ScopedDatabase(const QString& path)
    : m_connectionName(
        QStringLiteral("profile_state_fixture_%1").arg(QUuid::createUuid().toString(QUuid::Id128)))
    , database(QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName))
  {
    database.setDatabaseName(path);
  }

  ~ScopedDatabase()
  {
    database.close();
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connectionName);
  }

  ScopedDatabase(const ScopedDatabase&) = delete;
  ScopedDatabase& operator=(const ScopedDatabase&) = delete;

  QString m_connectionName;
  QSqlDatabase database;
};

dedup::ProfileLocatorExclusionRecord locator(const QString& path)
{
  dedup::ProfileLocatorExclusionRecord value;
  value.path = path;
  value.anchorScope = QStringLiteral("C:/photos");
  value.sourceCacheIdentity = QByteArray::fromHex("01020304");
  value.sourceIssueId = 7;
  value.sourceIssueOperation = QStringLiteral("query");
  value.sourceIssueTimestampMs = 80;
  value.createdMs = 90;
  return value;
}

}  // namespace

class ProfileStateStoreTests final : public QObject
{
  Q_OBJECT

private slots:
  void newStoreRequiresExplicitEmptyInitialization();
  void crudAdvancesRevisionAndDigest();
  void canonicalizesAndDeduplicatesPathIdentity();
  void rejectsInvalidAndConflictingCanonicalPaths();
  void canonicalizesPersistedRowsOnOpen();
  void absorbsIntrinsicProtectedRowsOnOpen();
  void exportImportAndValidatedBackupRoundTrip();
  void corruptAndFutureProfilesFailClosed();
  void rejectsSilentlyReplacedProfileFile();
  void rejectsPreexistingUnboundProfileFile();
  void opensUnusedProfileLeftByInterruptedFirstStart();
  void rejectsUnboundProfileWithRows();
  void rejectsOversizedProfileTablesBeforeLoading();
};

void ProfileStateStoreTests::newStoreRequiresExplicitEmptyInitialization()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  dedup::ProfileStateStore store(directory.filePath(QStringLiteral("profile.sqlite")));
  QString error;
  QVERIFY2(store.open(&error), qPrintable(error));
  const auto before = store.loadProvenance();
  QVERIFY(before.has_value());
  QCOMPARE(
    before->state,
    dedup::ProfileInitializationState::Uninitialized);
  QCOMPARE(before->origin, QStringLiteral("new"));
  QVERIFY2(store.initializeEmptyProfile(&error), qPrintable(error.isEmpty() ? QStringLiteral("(no error reported)") : error));
  const auto after = store.loadProvenance();
  QVERIFY(after.has_value());
  QCOMPARE(after->state, dedup::ProfileInitializationState::Initialized);
  QCOMPARE(after->origin, QStringLiteral("fresh"));
  QCOMPARE(after->sourceSchemaVersion, 0);
  QVERIFY(after->initializedMs > 0);
}

void ProfileStateStoreTests::crudAdvancesRevisionAndDigest()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  dedup::ProfileStateStore store(directory.filePath(QStringLiteral("profile.sqlite")));
  QString error;
  QVERIFY2(store.open(&error), qPrintable(error));
  QVector<dedup::ProfileScopeRecord> included{{QStringLiteral("C:/photos"), true}};
  QVector<dedup::ProfileScopeRecord> excluded{{QStringLiteral("C:/photos/private"), false}};
  QVector<dedup::ProfileLocatorExclusionRecord> exclusions{locator(QStringLiteral("C:/photos/private/secret.jpg"))};
  QVERIFY2(store.replaceConfiguration(included, excluded, exclusions, &error), qPrintable(error.isEmpty() ? QStringLiteral("(no error reported)") : error));
  auto snapshot = store.loadSnapshot();
  QVERIFY(snapshot.has_value());
  QCOMPARE(snapshot->revision, 1);
  QCOMPARE(snapshot->configurationDigest, dedup::ProfileStateStore::configurationDigest(*snapshot));
  QCOMPARE(snapshot->includedScopes.size(), 1);
  QCOMPARE(snapshot->excludedScopes.constFirst().enabled, false);
  QVERIFY(store.setScopeEnabled(
    dedup::ProfileScopeKind::Excluded,
    QStringLiteral("C:/photos/private"),
    true,
    &error));
  snapshot = store.loadSnapshot();
  QVERIFY(snapshot.has_value());
  QVERIFY(snapshot->revision >= 2);
  QCOMPARE(snapshot->excludedScopes.constFirst().enabled, true);
  QVERIFY(store.addLocatorExclusion(locator(QStringLiteral("C:/photos/private/new.jpg")), &error));
  snapshot = store.loadSnapshot();
  QVERIFY(snapshot.has_value());
  QCOMPARE(snapshot->revision, 3);
  QCOMPARE(snapshot->locatorExclusions.size(), 2);
  QVERIFY(store.removeLocatorExclusion(QStringLiteral("C:/photos/private/new.jpg"), &error));
  snapshot = store.loadSnapshot();
  QVERIFY(snapshot.has_value());
  QCOMPARE(snapshot->revision, 4);
  QCOMPARE(snapshot->locatorExclusions.size(), 1);
}

void ProfileStateStoreTests::canonicalizesAndDeduplicatesPathIdentity()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  dedup::ProfileStateStore store(directory.filePath(QStringLiteral("profile.sqlite")));
  QString error;
  QVERIFY2(store.open(&error), qPrintable(error));

  dedup::ProfileLocatorExclusionRecord first = locator(QStringLiteral("C:/photos/private/secret.jpg"));
  first.anchorScope = QStringLiteral("c:\\PHOTOS\\.");
  dedup::ProfileLocatorExclusionRecord duplicate = first;
  duplicate.path = QStringLiteral("c:\\photos\\private\\folder\\..\\secret.jpg");
  QVERIFY2(store.replaceConfiguration(
    {{QStringLiteral("C:/photos"), true},
     {QStringLiteral("c:\\PHOTOS\\."), true}},
    {{QStringLiteral("C:/photos/private"), false},
     {QStringLiteral("c:\\photos\\private\\."), false}},
    {first, duplicate},
    &error), qPrintable(error));

  const auto snapshot = store.loadSnapshot();
  QVERIFY(snapshot.has_value());
  QCOMPARE(snapshot->includedScopes.size(), 1);
  QCOMPARE(snapshot->excludedScopes.size(), 1);
  QCOMPARE(snapshot->locatorExclusions.size(), 1);
  QCOMPARE(snapshot->includedScopes.constFirst().path, QStringLiteral("C:/photos"));
  QCOMPARE(snapshot->excludedScopes.constFirst().path, QStringLiteral("C:/photos/private"));
  QCOMPARE(snapshot->locatorExclusions.constFirst().path, QStringLiteral("C:/photos/private/secret.jpg"));
  QCOMPARE(snapshot->locatorExclusions.constFirst().anchorScope, QStringLiteral("C:/PHOTOS"));

  const auto beforeRevision = snapshot->revision;
  QVERIFY2(store.replaceConfiguration(
    {{QStringLiteral("c:\\PHOTOS\\."), true}},
    {{QStringLiteral("c:\\photos\\private\\."), false}},
    {duplicate},
    &error), qPrintable(error));
  const auto afterEquivalentReplace = store.loadSnapshot();
  QVERIFY(afterEquivalentReplace.has_value());
  QCOMPARE(afterEquivalentReplace->revision, beforeRevision);

  QVERIFY2(store.setScopeEnabled(
    dedup::ProfileScopeKind::Included, QStringLiteral("c:\\photos\\."), false, &error), qPrintable(error));
  const auto afterToggle = store.loadSnapshot();
  QVERIFY(afterToggle.has_value());
  QCOMPARE(afterToggle->revision, beforeRevision + 1);
  QCOMPARE(afterToggle->includedScopes.constFirst().enabled, false);
  QVERIFY2(store.removeLocatorExclusion(
    QStringLiteral("C:\\PHOTOS\\private\\folder\\..\\secret.jpg"), &error), qPrintable(error));
  const auto afterRemove = store.loadSnapshot();
  QVERIFY(afterRemove.has_value());
  QVERIFY(afterRemove->locatorExclusions.isEmpty());
}

void ProfileStateStoreTests::rejectsInvalidAndConflictingCanonicalPaths()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  dedup::ProfileStateStore store(directory.filePath(QStringLiteral("profile.sqlite")));
  QString error;
  QVERIFY2(store.open(&error), qPrintable(error));
  QVERIFY(!store.replaceConfiguration(
    {{QStringLiteral("C:/photos"), true}, {QStringLiteral("c:\\photos\\."), false}},
    {},
    {},
    &error));
  QVERIFY(error.contains(QStringLiteral("conflicting"), Qt::CaseInsensitive));
  error.clear();
  QVERIFY(!store.replaceConfiguration(
    {{QStringLiteral("photos"), true}}, {}, {}, &error));
  QVERIFY(error.contains(QStringLiteral("absolute"), Qt::CaseInsensitive));
  error.clear();
  QVERIFY(!store.addLocatorExclusion(locator(QStringLiteral("C:/photos/bad:name.jpg")), &error));
  QVERIFY(error.contains(QStringLiteral("valid Windows"), Qt::CaseInsensitive));
  error.clear();
  QVERIFY(!store.removeLocatorExclusion(QStringLiteral("not-absolute"), &error));
  QVERIFY(error.contains(QStringLiteral("absolute"), Qt::CaseInsensitive));
}

void ProfileStateStoreTests::canonicalizesPersistedRowsOnOpen()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("profile.sqlite"));
  QString error;
  {
    dedup::ProfileStateStore store(path);
    QVERIFY2(store.open(&error), qPrintable(error));
    QVERIFY2(store.replaceConfiguration(
      {{QStringLiteral("C:/Photos"), true}},
      {{QStringLiteral("C:/Photos/Private"), true}},
      {locator(QStringLiteral("C:/Photos/Private/file.jpg"))},
      &error), qPrintable(error));
    store.close();
  }
  {
    ScopedDatabase database(path);
    QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
    QSqlQuery query(database.database);
    QVERIFY(query.prepare(QStringLiteral("UPDATE profile_scopes SET path=? WHERE scope_kind=0")));
    query.bindValue(0, QStringLiteral("c:\\PHOTOS\\."));
    QVERIFY(query.exec());
    QVERIFY(query.prepare(QStringLiteral(
      "UPDATE profile_metadata SET config_digest=? WHERE singleton=1")));
    dedup::ProfileConfigurationSnapshot raw;
    raw.includedScopes = {{QStringLiteral("c:\\PHOTOS\\."), true}};
    raw.excludedScopes = {{QStringLiteral("C:/Photos/Private"), true}};
    raw.locatorExclusions = {locator(QStringLiteral("C:/Photos/Private/file.jpg"))};
    query.bindValue(0, dedup::ProfileStateStore::configurationDigest(raw));
    QVERIFY(query.exec());
  }
  dedup::ProfileStateStore reopened(path);
  QVERIFY2(reopened.open(&error), qPrintable(error));
  const auto snapshot = reopened.loadSnapshot();
  QVERIFY(snapshot.has_value());
  QCOMPARE(snapshot->includedScopes.constFirst().path, QStringLiteral("C:/PHOTOS"));
  QCOMPARE(snapshot->revision, 2);
}

void ProfileStateStoreTests::absorbsIntrinsicProtectedRowsOnOpen()
{
#ifndef Q_OS_WIN
  QSKIP("Intrinsic Windows root protection is only active on Windows.");
#else
  wchar_t windowsDirectory[MAX_PATH]{};
  const UINT length = GetWindowsDirectoryW(windowsDirectory, MAX_PATH);
  QVERIFY(length > 0U && length < MAX_PATH);
  const QString protectedRoot = QString::fromWCharArray(windowsDirectory, static_cast<int>(length));

  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString profilePath = directory.filePath(QStringLiteral("profile.sqlite"));
  QString error;
  {
    dedup::ProfileStateStore initial(profilePath);
    QVERIFY2(initial.open(&error), qPrintable(error));
    QVERIFY2(initial.initializeEmptyProfile(&error), qPrintable(error));
    initial.close();
  }

  const QString nestedLookalike = QDir(directory.path()).filePath(QStringLiteral("Windows"));
  dedup::ProfileConfigurationSnapshot raw;
  raw.includedScopes = {
    {protectedRoot, true},
    {nestedLookalike, true},
  };
  raw.excludedScopes = {{QDir(protectedRoot).filePath(QStringLiteral("System32")), true}};
  raw.locatorExclusions = {locator(QDir(protectedRoot).filePath(QStringLiteral("system.dat")))};
  raw.locatorExclusions[0].anchorScope = protectedRoot;
  raw.locatorExclusions[0].sourceCacheIdentity.clear();
  raw.locatorExclusions[0].sourceIssueId = 0;
  raw.locatorExclusions[0].sourceIssueOperation.clear();
  raw.locatorExclusions[0].sourceIssueTimestampMs = 0;
  raw.locatorExclusions[0].createdMs = 1;
  for (const QString& applicationDirectory : dedup::intrinsicApplicationDirectoryPrefixes())
  {
    raw.includedScopes.push_back({applicationDirectory, true});
    raw.excludedScopes.push_back(
      {QDir(applicationDirectory).filePath(QStringLiteral("generated")), true});
    dedup::ProfileLocatorExclusionRecord applicationLocator =
      locator(QDir(applicationDirectory).filePath(QStringLiteral("generated/cache.bin")));
    applicationLocator.anchorScope = applicationDirectory;
    applicationLocator.sourceCacheIdentity.clear();
    applicationLocator.sourceIssueId = 0;
    applicationLocator.sourceIssueOperation.clear();
    applicationLocator.sourceIssueTimestampMs = 0;
    applicationLocator.createdMs = 2;
    raw.locatorExclusions.push_back(std::move(applicationLocator));
  }
  {
    ScopedDatabase database(profilePath);
    QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
    QSqlQuery query(database.database);
    QVERIFY(query.prepare(QStringLiteral(
      "INSERT INTO profile_scopes(scope_kind,path,enabled) VALUES(?,?,?)")));
    const auto insertScopes = [&](const QVector<dedup::ProfileScopeRecord>& scopes, const int kind) {
      for (const dedup::ProfileScopeRecord& scope : scopes)
      {
        query.bindValue(0, kind);
        query.bindValue(1, scope.path);
        query.bindValue(2, scope.enabled ? 1 : 0);
        QVERIFY(query.exec());
        query.finish();
      }
    };
    insertScopes(raw.includedScopes, 0);
    insertScopes(raw.excludedScopes, 1);
    QVERIFY(query.prepare(QStringLiteral(
      "INSERT INTO profile_locator_exclusions(path,anchor_scope,source_issue_id,created_ms) "
      "VALUES(?,?,?,?)")));
    for (const dedup::ProfileLocatorExclusionRecord& exclusion : raw.locatorExclusions)
    {
      query.bindValue(0, exclusion.path);
      query.bindValue(1, exclusion.anchorScope);
      query.bindValue(2, 0);
      query.bindValue(3, exclusion.createdMs);
      QVERIFY(query.exec());
      query.finish();
    }
    QVERIFY(query.prepare(QStringLiteral(
      "UPDATE profile_metadata SET revision=1,config_digest=?,initialization_state=1 "
      "WHERE singleton=1")));
    query.bindValue(0, dedup::ProfileStateStore::configurationDigest(raw));
    QVERIFY(query.exec());
  }

  dedup::ProfileStateStore reopened(profilePath);
  QVERIFY2(reopened.open(&error), qPrintable(error));
  const auto snapshot = reopened.loadSnapshot();
  QVERIFY(snapshot.has_value());
  QCOMPARE(snapshot->includedScopes.size(), 1);
  QCOMPARE(snapshot->includedScopes.constFirst().path, nestedLookalike);
  QVERIFY(snapshot->excludedScopes.isEmpty());
  QVERIFY(snapshot->locatorExclusions.isEmpty());
  QVERIFY(snapshot->revision >= 2);
  QVERIFY(dedup::isIntrinsicProtectedRootPath(
    (protectedRoot + QStringLiteral("/UserFile")).toStdWString()));
#endif
}

void ProfileStateStoreTests::exportImportAndValidatedBackupRoundTrip()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  QString error;
  dedup::ProfileStateStore source(directory.filePath(QStringLiteral("source.sqlite")));
  QVERIFY2(source.open(&error), qPrintable(error));
  QVERIFY2(source.replaceConfiguration(
    {{QStringLiteral("D:/media"), true}},
    {{QStringLiteral("D:/media/cache"), true}},
    {locator(QStringLiteral("D:/media/cache/ignored.jpg"))},
    &error), qPrintable(error.isEmpty() ? QStringLiteral("(no error reported)") : error));
  const QString exportPath = directory.filePath(QStringLiteral("profile.json"));
  QVERIFY2(source.exportConfiguration(exportPath, &error), qPrintable(error));
  const QString backupPath = directory.filePath(QStringLiteral("profile-backup.sqlite"));
  QVERIFY2(source.backupDatabase(backupPath, &error), qPrintable(error));
  dedup::ProfileStateHealth backupHealth;
  QVERIFY2(dedup::ProfileStateStore::validateDatabaseFile(backupPath, &backupHealth, &error), qPrintable(error));
  QVERIFY(backupHealth.ready);
  QCOMPARE(backupHealth.revision, 1);

  dedup::ProfileStateStore imported(directory.filePath(QStringLiteral("imported.sqlite")));
  QVERIFY2(imported.open(&error), qPrintable(error));
  QVERIFY2(imported.importConfiguration(exportPath, false, &error), qPrintable(error));
  const auto sourceSnapshot = source.loadSnapshot();
  const auto importedSnapshot = imported.loadSnapshot();
  QVERIFY(sourceSnapshot.has_value());
  QVERIFY(importedSnapshot.has_value());
  QCOMPARE(importedSnapshot->configurationDigest, sourceSnapshot->configurationDigest);
  QCOMPARE(importedSnapshot->includedScopes, sourceSnapshot->includedScopes);
  QCOMPARE(importedSnapshot->excludedScopes, sourceSnapshot->excludedScopes);
  QCOMPARE(importedSnapshot->locatorExclusions, sourceSnapshot->locatorExclusions);
}

void ProfileStateStoreTests::corruptAndFutureProfilesFailClosed()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  QString error;
  const QString futurePath = directory.filePath(QStringLiteral("future.sqlite"));
  {
    ScopedDatabase database(futurePath);
    QVERIFY(database.database.open());
    QSqlQuery query(database.database);
    QVERIFY(query.exec(QStringLiteral("PRAGMA user_version=99")));
  }
  dedup::ProfileStateStore future(futurePath);
  QVERIFY(!future.open(&error));
  QVERIFY(error.contains(QStringLiteral("newer")));

  const QString corruptPath = directory.filePath(QStringLiteral("corrupt.sqlite"));
  QFile corrupt(corruptPath);
  QVERIFY(corrupt.open(QIODevice::WriteOnly));
  QVERIFY(corrupt.write("not sqlite") > 0);
  corrupt.close();
  dedup::ProfileStateHealth health;
  QVERIFY(!dedup::ProfileStateStore::validateDatabaseFile(corruptPath, &health, &error));
  QVERIFY(!health.ready);
}

void ProfileStateStoreTests::rejectsSilentlyReplacedProfileFile()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("profile.sqlite"));
  QString error;
  {
    dedup::ProfileStateStore store(path);
    QVERIFY2(store.open(&error), qPrintable(error));
    QVERIFY2(store.initializeEmptyProfile(&error), qPrintable(error));
    const dedup::ProfileStateHealth health = store.health();
    QVERIFY(health.identityBound);
    QVERIFY(health.identityVerified);
    QCOMPARE(health.databaseIdentity.size(), 24);
    QCOMPARE(health.parentIdentity.size(), 24);
    store.close();
  }

  const QString retained = directory.filePath(QStringLiteral("original.sqlite"));
  QVERIFY(QFile::rename(path, retained));
  QVERIFY(QFile::copy(retained, path));
  dedup::ProfileStateStore replacement(path);
  const bool openedReplacement = replacement.open(&error);
  QVERIFY(!openedReplacement);
  QVERIFY(error.contains(QStringLiteral("replaced"), Qt::CaseInsensitive));
  QVERIFY(!replacement.isOpen());
}

void ProfileStateStoreTests::rejectsPreexistingUnboundProfileFile()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("profile.sqlite"));
  const QString retained = directory.filePath(QStringLiteral("retained.sqlite"));
  const QString candidatePath = directory.filePath(QStringLiteral("candidate.sqlite"));
  QString error;

  {
    dedup::ProfileStateStore original(path);
    QVERIFY2(original.open(&error), qPrintable(error));
    QVERIFY2(original.initializeEmptyProfile(&error), qPrintable(error));
  }
  QVERIFY(QFile::rename(path, retained));

  {
    dedup::ProfileStateStore candidate(candidatePath);
    QVERIFY2(candidate.open(&error), qPrintable(error));
    QVERIFY2(candidate.initializeEmptyProfile(&error), qPrintable(error));
  }
  {
    ScopedDatabase candidate(candidatePath);
    QVERIFY2(candidate.database.open(), qPrintable(candidate.database.lastError().text()));
    QSqlQuery query(candidate.database);
    QVERIFY(query.exec(QStringLiteral(
      "UPDATE profile_metadata SET database_locator='',database_identity=X'',parent_identity=X'' "
      "WHERE singleton=1")));
    QCOMPARE(query.numRowsAffected(), 1);
  }
  QVERIFY(QFile::copy(candidatePath, path));

  dedup::ProfileStateStore replacement(path);
  QVERIFY(!replacement.open(&error));
  QVERIFY(error.contains(QStringLiteral("no trusted physical identity"), Qt::CaseInsensitive));
  QVERIFY(!replacement.isOpen());
}

void ProfileStateStoreTests::opensUnusedProfileLeftByInterruptedFirstStart()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  QString error;

  // The process died right after SQLite created the file.
  const QString emptyPath = directory.filePath(QStringLiteral("empty.sqlite"));
  QFile empty(emptyPath);
  QVERIFY(empty.open(QIODevice::WriteOnly));
  empty.close();
  {
    dedup::ProfileStateStore store(emptyPath);
    QVERIFY2(store.open(&error), qPrintable(error));
  }

  // The process died between the schema commit and the identity binding.
  const QString schemaPath = directory.filePath(QStringLiteral("schema.sqlite"));
  {
    dedup::ProfileStateStore store(schemaPath);
    QVERIFY2(store.open(&error), qPrintable(error));
  }
  {
    ScopedDatabase profile(schemaPath);
    QVERIFY(profile.database.open());
    QSqlQuery query(profile.database);
    QVERIFY(query.exec(QStringLiteral(
      "UPDATE profile_metadata SET database_locator='',database_identity=X'',parent_identity=X''")));
    QCOMPARE(query.numRowsAffected(), 1);
  }
  for (int start = 0; start < 2; ++start)
  {
    dedup::ProfileStateStore store(schemaPath);
    QVERIFY2(store.open(&error), qPrintable(error));
    QVERIFY(store.health().identityBound);
    if (start == 0)
    {
      QVERIFY2(
        store.replaceConfiguration({{QStringLiteral("D:/Photos"), true}}, {}, {}, &error),
        qPrintable(error));
    }
  }
}

void ProfileStateStoreTests::rejectsUnboundProfileWithRows()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("rows.sqlite"));
  QString error;
  {
    dedup::ProfileStateStore store(path);
    QVERIFY2(store.open(&error), qPrintable(error));
    QVERIFY2(
      store.replaceConfiguration({{QStringLiteral("D:/Photos"), true}}, {}, {}, &error),
      qPrintable(error));
  }
  {
    ScopedDatabase profile(path);
    QVERIFY(profile.database.open());
    QSqlQuery query(profile.database);
    QVERIFY(query.exec(QStringLiteral(
      "UPDATE profile_metadata SET database_locator='',database_identity=X'',parent_identity=X'',"
      "revision=0,initialization_state=0")));
  }
  dedup::ProfileStateStore store(path);
  QVERIFY(!store.open(&error));
  QVERIFY2(error.contains(QStringLiteral("no trusted physical identity")), qPrintable(error));
}

void ProfileStateStoreTests::rejectsOversizedProfileTablesBeforeLoading()
{
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString path = directory.filePath(QStringLiteral("profile.sqlite"));
  QString error;
  {
    dedup::ProfileStateStore store(path);
    QVERIFY2(store.open(&error), qPrintable(error));
    QVERIFY2(store.initializeEmptyProfile(&error), qPrintable(error));
  }
  {
    ScopedDatabase database(path);
    QVERIFY2(database.database.open(), qPrintable(database.database.lastError().text()));
    QSqlQuery insert(database.database);
    QVERIFY2(insert.exec(QStringLiteral(
      "WITH RECURSIVE generated(value) AS ("
      "VALUES(0) UNION ALL SELECT value+1 FROM generated WHERE value<100000) "
      "INSERT INTO profile_scopes(scope_kind,path,enabled) "
      "SELECT 0,printf('C:/oversized/%06d',value),1 FROM generated")),
      qPrintable(insert.lastError().text()));
  }

  dedup::ProfileStateStore oversized(path);
  QVERIFY(!oversized.open(&error));
  QVERIFY(error.contains(QStringLiteral("100000-row safety limit"), Qt::CaseInsensitive));
  QVERIFY(!oversized.isOpen());
}

QTEST_GUILESS_MAIN(ProfileStateStoreTests)

#include "ProfileStateStoreTests.moc"
