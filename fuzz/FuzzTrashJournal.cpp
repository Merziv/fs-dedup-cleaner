#include "TrashJournal.h"

#include <QtCore/QByteArray>
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QString>
#include <QtCore/QTemporaryDir>
#include <QtCore/QUuid>
#include <QtCore/QtGlobal>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlQuery>
#include <QtSql/QSqlRecord>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace {

QCoreApplication& application()
{
  static int argc = 1;
  static char name[] = "trash-journal-fuzz";
  static char* argv[] = {name, nullptr};
  static QCoreApplication instance(argc, argv);
  return instance;
}

QByteArray boundedBytes(
  const std::uint8_t* data,
  const std::size_t size,
  const std::size_t offset,
  const qsizetype maximum)
{
  if (offset >= size)
  {
    return {};
  }
  const qsizetype available = static_cast<qsizetype>(size - offset);
  return QByteArray(reinterpret_cast<const char*>(data + offset), std::min(available, maximum));
}

class FuzzDatabase final
{
public:
  FuzzDatabase()
    : m_directory(QDir(QDir::tempPath()).filePath(QStringLiteral("fsdc-trash-journal-fuzz-XXXXXX")))
    , m_connectionName(
        QStringLiteral("trash_journal_fuzz_%1").arg(QUuid::createUuid().toString(QUuid::Id128)))
  {
    m_directory.setAutoRemove(true);
    if (!m_directory.isValid())
    {
      qFatal("Cannot create the bounded TrashJournal fuzz directory");
    }
    m_database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_database.setDatabaseName(
      QDir(m_directory.path()).filePath(QStringLiteral("trash-journal.sqlite")));
    if (!m_database.open())
    {
      qFatal("QSQLITE is required by the TrashJournal fuzz target");
    }
    if (!TrashJournal::ensureSchema(m_database))
    {
      qFatal("TrashJournal file-backed schema creation failed");
    }

    QSqlQuery limits(m_database);
    if (
      !limits.exec(QStringLiteral("PRAGMA wal_autocheckpoint = 32")) || !limits.next()
      || limits.value(0).toInt() != 32)
    {
      qFatal("Cannot bound the TrashJournal fuzz WAL checkpoint interval");
    }
    limits.finish();
    if (
      !limits.exec(QStringLiteral("PRAGMA journal_size_limit = 1048576")) || !limits.next()
      || limits.value(0).toLongLong() != kJournalSizeLimitBytes)
    {
      qFatal("Cannot bound the TrashJournal fuzz WAL size");
    }
    limits.finish();

    // The validation runner uses this abrupt-exit seam to prove that its
    // per-process TEMP sandbox removes the real SQLite database and sidecars
    // even when C++ static destructors do not run.
    if (qEnvironmentVariableIsSet("FSDC_TRASH_JOURNAL_FUZZ_ABORT_AFTER_INIT"))
    {
      std::_Exit(kAbnormalTerminationSelfTestExitCode);
    }
  }

  ~FuzzDatabase()
  {
    if (m_database.isOpen())
    {
      m_database.close();
    }
    m_database = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connectionName);
  }

  FuzzDatabase(const FuzzDatabase&) = delete;
  FuzzDatabase& operator=(const FuzzDatabase&) = delete;

  QSqlDatabase& reset()
  {
    if (!m_database.transaction())
    {
      qFatal("Cannot begin a TrashJournal fuzz reset transaction");
    }
    QSqlQuery cleanup(m_database);
    const QStringList statements{
      QStringLiteral("DELETE FROM trash_items"),
      QStringLiteral("DELETE FROM trash_operations"),
      QStringLiteral(
        "DELETE FROM sqlite_sequence WHERE name IN ('trash_items','trash_operations')"),
    };
    for (const QString& statement : statements)
    {
      if (!cleanup.exec(statement))
      {
        m_database.rollback();
        qFatal("Cannot reset the TrashJournal fuzz database");
      }
      cleanup.finish();
    }
    if (!m_database.commit())
    {
      m_database.rollback();
      qFatal("Cannot commit the TrashJournal fuzz reset");
    }

    ++m_iterations;
    if ((m_iterations % 1024U) == 0U)
    {
      QSqlQuery checkpoint(m_database);
      if (
        !checkpoint.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")) || !checkpoint.next()
        || checkpoint.record().count() != 3 || checkpoint.value(0).toInt() != 0
        || checkpoint.value(1).toInt() != 0 || checkpoint.value(2).toInt() != 0
        || checkpoint.next())
      {
        qFatal("TrashJournal fuzz WAL did not truncate to the exact (0,0,0) checkpoint state");
      }
      checkpoint.finish();
    }
    return m_database;
  }

private:
  static constexpr qint64 kJournalSizeLimitBytes = 1'048'576;
  static constexpr int kAbnormalTerminationSelfTestExitCode = 198;

  QTemporaryDir m_directory;
  QString m_connectionName;
  QSqlDatabase m_database;
  quint64 m_iterations = 0;
};

QSqlDatabase& fuzzDatabase()
{
  static FuzzDatabase database;
  return database.reset();
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, const std::size_t size)
{
  if (data == nullptr || size > 256U * 1024U)
  {
    return 0;
  }
  Q_UNUSED(application());

  QSqlDatabase& database = fuzzDatabase();

  QByteArray seed = boundedBytes(data, size, 0, 4096);
  if (seed.isEmpty())
  {
    seed = QByteArrayLiteral("fuzz");
  }
  QString originalPath = QString::fromUtf8(seed);
  originalPath.remove(QChar::Null);
  if (originalPath.isEmpty())
  {
    originalPath = QStringLiteral("C:/fuzz/item.bin");
  }

  TrashJournal::ItemInput input;
  input.originalPath = originalPath;
  input.pathKey = originalPath.toCaseFolded();
  input.volumeSerial = size >= 8 ? static_cast<quint64>(data[0]) << 56U | size : size;
  input.fileId = seed.left(16).leftJustified(16, '\0', true);
  input.expectedSha256 = seed.left(32).leftJustified(32, '\0', true);

  auto begun = TrashJournal::beginOperation(database, {input});
  if (!begun || begun->items.size() != 1)
  {
    qFatal("valid TrashJournal input did not serialize");
  }
  const qint64 itemId = begun->items.constFirst().itemId;
  const qint64 operationId = begun->operation.operationId;

  const TrashJournal::ItemState updateState = size > 1 && (data[1] & 1U) != 0U
                                                ? TrashJournal::ItemState::Staged
                                                : TrashJournal::ItemState::Pending;
  Q_UNUSED(
    TrashJournal::updateItem(
      database, {itemId, QStringLiteral("C:/fuzz/staged.bin"), updateState, QString()}));

  QSqlQuery mutation(database);
  const unsigned selector = size == 0 ? 0U : data[0] % 6U;
  switch (selector)
  {
    case 0:
      mutation.prepare(QStringLiteral("UPDATE trash_items SET state = ? WHERE item_id = ?"));
      mutation.bindValue(0, QString::fromUtf8(seed));
      break;
    case 1:
      mutation.prepare(QStringLiteral("UPDATE trash_items SET file_id = ? WHERE item_id = ?"));
      mutation.bindValue(0, seed);
      break;
    case 2:
      mutation.prepare(
        QStringLiteral("UPDATE trash_items SET expected_sha256 = ? WHERE item_id = ?"));
      mutation.bindValue(0, seed);
      break;
    case 3:
      mutation.prepare(
        QStringLiteral("UPDATE trash_items SET original_path = NULL WHERE item_id = ?"));
      break;
    case 4:
      mutation.prepare(QStringLiteral("UPDATE trash_items SET path_key = NULL WHERE item_id = ?"));
      break;
    default:
      mutation.prepare(
        QStringLiteral("UPDATE trash_operations SET state = ? WHERE operation_id = ?"));
      mutation.bindValue(0, QString::fromUtf8(seed));
      mutation.bindValue(1, operationId);
      Q_UNUSED(mutation.exec());
      mutation.finish();
      mutation.clear();
      break;
  }
  if (selector < 5U)
  {
    mutation.bindValue(mutation.boundValues().size(), itemId);
    Q_UNUSED(mutation.exec());
  }

  const auto loaded = TrashJournal::loadIncompleteItems(database);
  if (loaded)
  {
    const auto callback =
      [](const TrashJournal::ItemRecord&) -> TrashJournal::Result<TrashJournal::ReconcileDecision> {
        return TrashJournal::ReconcileDecision{
          TrashJournal::ItemState::Failed, std::nullopt, QStringLiteral("fuzz reconciliation")};
      };
    for (const TrashJournal::ItemRecord& item : *loaded)
    {
      const auto update = TrashJournal::decideItem(callback, item);
      if (update)
      {
        Q_UNUSED(TrashJournal::updateItem(database, *update));
      }
    }
  }
  Q_UNUSED(
    TrashJournal::finishOperation(
      database, operationId, TrashJournal::OperationState::Failed, QStringLiteral("fuzz finish")));
  return 0;
}
