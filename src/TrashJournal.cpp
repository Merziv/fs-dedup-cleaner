#include "TrashJournal.h"

#include "FileIdentityQt.h"

#include <QtCore/QDateTime>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtCore/QStringList>
#include <QtCore/QVariant>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <exception>
#include <utility>

namespace {
using Error = TrashJournal::Error;
using ErrorCode = TrashJournal::ErrorCode;
using ItemRecord = TrashJournal::ItemRecord;
using ItemState = TrashJournal::ItemState;
using OperationRecord = TrashJournal::OperationRecord;
using OperationState = TrashJournal::OperationState;

template<typename T>
using Result = TrashJournal::Result<T>;

constexpr qsizetype kFileIdSize = 16;
constexpr qsizetype kSha256Size = 32;

struct ColumnSpec
{
  QString name;
  QString type;
  bool notNull = false;
  int primaryKeyPosition = 0;
  int hidden = 0;
};

struct IndexSpec
{
  QString name;
  QStringList columns;
  bool unique = false;
  QString origin;
  bool partial = false;
};

struct ItemStateSnapshot
{
  ItemState state = ItemState::Pending;
  QString error;
};

QString metadataTableSql(const bool idempotent)
{
  return QStringLiteral(
           "CREATE TABLE %1trash_journal_metadata ("
           "singleton INTEGER PRIMARY KEY CHECK(singleton = 1),"
           "schema_version INTEGER NOT NULL CHECK(schema_version = 1)"
           ")")
    .arg(idempotent ? QStringLiteral("IF NOT EXISTS ") : QString());
}

QString operationsTableSql(const bool idempotent)
{
  return QStringLiteral(
           "CREATE TABLE %1trash_operations ("
           "operation_id INTEGER PRIMARY KEY AUTOINCREMENT,"
           "state TEXT NOT NULL CHECK(state IN "
           "('pending','staged','moved','reconciled','rolled_back','failed')) ,"
           "created_at_ms INTEGER NOT NULL,"
           "updated_at_ms INTEGER NOT NULL,"
           "finished_at_ms INTEGER,"
           "error TEXT NOT NULL DEFAULT '',"
           "CHECK(finished_at_ms IS NULL OR finished_at_ms >= created_at_ms),"
           "CHECK(state <> 'failed' OR error <> '')"
           ")")
    .arg(idempotent ? QStringLiteral("IF NOT EXISTS ") : QString());
}

QString itemsTableSql(const bool idempotent)
{
  return QStringLiteral(
           "CREATE TABLE %1trash_items ("
           "item_id INTEGER PRIMARY KEY AUTOINCREMENT,"
           "operation_id INTEGER NOT NULL,"
           "ordinal INTEGER NOT NULL CHECK(ordinal >= 0),"
           "state TEXT NOT NULL CHECK(state IN "
           "('pending','staged','moved','reconciled','rolled_back','failed')) ,"
           "original_path TEXT NOT NULL CHECK(original_path <> ''),"
           "staged_path TEXT NOT NULL DEFAULT '',"
           "path_key TEXT NOT NULL CHECK(path_key <> ''),"
           "volume_serial BLOB NOT NULL "
           "CHECK(typeof(volume_serial) = 'blob' AND length(volume_serial) = 8),"
           "file_id BLOB NOT NULL CHECK(typeof(file_id) = 'blob' AND length(file_id) = 16),"
           "expected_sha256 BLOB NOT NULL "
           "CHECK(typeof(expected_sha256) = 'blob' AND length(expected_sha256) = 32),"
           "error TEXT NOT NULL DEFAULT '',"
           "created_at_ms INTEGER NOT NULL,"
           "updated_at_ms INTEGER NOT NULL,"
           "FOREIGN KEY(operation_id) REFERENCES trash_operations(operation_id) ON DELETE "
           "RESTRICT,"
           "UNIQUE(operation_id, ordinal),"
           "UNIQUE(operation_id, path_key),"
           "CHECK(state NOT IN ('staged','moved') OR staged_path <> ''),"
           "CHECK(state <> 'failed' OR error <> '')"
           ")")
    .arg(idempotent ? QStringLiteral("IF NOT EXISTS ") : QString());
}

QString incompleteOperationsIndexSql(const bool idempotent)
{
  return QStringLiteral(
           "CREATE INDEX %1idx_trash_operations_incomplete "
           "ON trash_operations(finished_at_ms, operation_id)")
    .arg(idempotent ? QStringLiteral("IF NOT EXISTS ") : QString());
}

QString operationStateItemsIndexSql(const bool idempotent)
{
  return QStringLiteral(
           "CREATE INDEX %1idx_trash_items_operation_state "
           "ON trash_items(operation_id, state, ordinal)")
    .arg(idempotent ? QStringLiteral("IF NOT EXISTS ") : QString());
}

Error makeError(const ErrorCode code, QString message)
{
  Error error;
  error.code = code;
  error.message = std::move(message);
  return error;
}

QString nonNullText(const QString& value)
{
  return value.isNull() ? QStringLiteral("") : value;
}

Error makeSqlError(const ErrorCode code, QString context, const QSqlError& sqlError)
{
  Error error;
  error.code = code;
  error.driverText = sqlError.driverText();
  error.databaseText = sqlError.databaseText();
  error.nativeErrorCode = sqlError.nativeErrorCode();

  const QString detail = sqlError.text().trimmed();
  error.message =
    detail.isEmpty() ? std::move(context) : QStringLiteral("%1: %2").arg(context, detail);
  return error;
}

Error appendRollbackFailure(QSqlDatabase& database, Error error)
{
  if (database.rollback()) return error;

  const QSqlError rollbackError = database.lastError();
  const QString rollbackDetail = rollbackError.text().trimmed();
  error.message += rollbackDetail.isEmpty()
                     ? QStringLiteral("; rollback failed")
                     : QStringLiteral("; rollback failed: %1").arg(rollbackDetail);
  return error;
}

template<typename T>
Result<T> failAndRollback(QSqlDatabase& database, Error error)
{
  return std::unexpected(appendRollbackFailure(database, std::move(error)));
}

Result<void> ensureDatabaseReady(const QSqlDatabase& database)
{
  if (!database.isValid())
  {
    return std::unexpected(
      makeError(ErrorCode::InvalidDatabase, QStringLiteral("The SQL connection is invalid")));
  }

  if (!database.isOpen())
  {
    return std::unexpected(
      makeError(ErrorCode::DatabaseNotOpen, QStringLiteral("The SQL connection is not open")));
  }

  if (database.driverName().compare(QStringLiteral("QSQLITE"), Qt::CaseInsensitive) != 0)
  {
    return std::unexpected(makeError(
      ErrorCode::UnsupportedDatabaseDriver,
      QStringLiteral("TrashJournal requires QSQLITE, not %1").arg(database.driverName())));
  }

  return {};
}

Result<void>
  executeDirectStatement(QSqlDatabase& database, const QString& sql, const QString& context)
{
  QSqlQuery query(database);
  if (!query.exec(sql))
  {
    return std::unexpected(makeSqlError(ErrorCode::ExecutionFailed, context, query.lastError()));
  }
  return {};
}

// Restores the connection's previous synchronous level once a journal call
// has committed. The journal may run on the shared DbWriteCoordinator
// connection, whose ordinary scan writes deliberately use NORMAL; leaving FULL
// behind would make every later scan commit fsync as well.
class SynchronousModeRestore final
{
public:
  SynchronousModeRestore() = default;
  SynchronousModeRestore(QSqlDatabase& database, const int previousMode)
    : m_database(&database)
    , m_previousMode(previousMode)
  {
  }
  SynchronousModeRestore(SynchronousModeRestore&& other) noexcept
    : m_database(std::exchange(other.m_database, nullptr))
    , m_previousMode(other.m_previousMode)
  {
  }
  SynchronousModeRestore& operator=(SynchronousModeRestore&&) = delete;
  SynchronousModeRestore(const SynchronousModeRestore&) = delete;
  SynchronousModeRestore& operator=(const SynchronousModeRestore&) = delete;
  ~SynchronousModeRestore()
  {
    if (m_database == nullptr || !m_database->isOpen()) return;
    QSqlQuery restore(*m_database);
    static_cast<void>(
      restore.exec(QStringLiteral("PRAGMA synchronous = %1").arg(m_previousMode)));
  }

private:
  QSqlDatabase* m_database = nullptr;
  int m_previousMode = 0;
};

Result<SynchronousModeRestore> configureSafetyCriticalDurability(QSqlDatabase& database)
{
#if defined(FSDC_TRASH_JOURNAL_FUZZ_UNSAFE_SYNC) \
  && defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
  static thread_local QSet<QString> configuredFuzzConnections;
  if (configuredFuzzConnections.contains(database.connectionName()))
  {
    return SynchronousModeRestore{};
  }
#endif

  QSqlQuery databaseList(database);
  if (!databaseList.exec(QStringLiteral("PRAGMA database_list")))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to inspect the trash journal SQLite backing store"),
      databaseList.lastError()));
  }
  QString mainDatabasePath;
  while (databaseList.next())
  {
    if (databaseList.value(1).toString() == QStringLiteral("main"))
    {
      mainDatabasePath = databaseList.value(2).toString().trimmed();
      break;
    }
  }
  if (databaseList.lastError().isValid())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed while inspecting the trash journal SQLite backing store"),
      databaseList.lastError()));
  }
  if (
    mainDatabasePath.isEmpty()
    || mainDatabasePath.compare(QStringLiteral(":memory:"), Qt::CaseInsensitive) == 0)
  {
    return std::unexpected(makeError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("TrashJournal requires a durable file-backed SQLite main database")));
  }
  databaseList.finish();

  QSqlQuery negotiateJournalMode(database);
  if (
    !negotiateJournalMode.exec(QStringLiteral("PRAGMA main.journal_mode = WAL"))
    || !negotiateJournalMode.next())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to negotiate WAL mode for the file-backed trash journal"),
      negotiateJournalMode.lastError()));
  }
  const QString negotiatedJournalMode =
    negotiateJournalMode.value(0).toString().trimmed().toLower();
  if (negotiatedJournalMode != QStringLiteral("wal"))
  {
    return std::unexpected(makeError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("SQLite refused durable WAL mode for the trash journal (returned '%1')")
        .arg(negotiatedJournalMode)));
  }
  negotiateJournalMode.finish();

  QSqlQuery verifyJournalMode(database);
  if (
    !verifyJournalMode.exec(QStringLiteral("PRAGMA main.journal_mode"))
    || !verifyJournalMode.next())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to verify the trash journal SQLite journal mode"),
      verifyJournalMode.lastError()));
  }
  const QString effectiveJournalMode = verifyJournalMode.value(0).toString().trimmed().toLower();
  if (effectiveJournalMode != QStringLiteral("wal"))
  {
    return std::unexpected(makeError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Trash journal SQLite mode is not durable WAL (returned '%1')")
        .arg(effectiveJournalMode)));
  }
  verifyJournalMode.finish();

#if defined(FSDC_TRASH_JOURNAL_FUZZ_UNSAFE_SYNC) \
  && defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
  // The libFuzzer-only target exercises journal parsing/state transitions on a
  // bounded file-backed WAL without forcing several physical fsyncs per input.
  // Both target-private macros are required so this cannot be selected by any
  // product or ordinary test build accidentally.
  constexpr int kRequiredSynchronousMode = 0;
  const QString synchronousAssignment = QStringLiteral("PRAGMA synchronous = OFF");
  const QString synchronousDescription = QStringLiteral("fuzzer-only OFF synchronous mode");
#else
  constexpr int kRequiredSynchronousMode = 2;
  const QString synchronousAssignment = QStringLiteral("PRAGMA synchronous = FULL");
  const QString synchronousDescription = QStringLiteral("FULL SQLite durability");
#endif
  QSqlQuery previousSynchronous(database);
  if (!previousSynchronous.exec(QStringLiteral("PRAGMA synchronous")) || !previousSynchronous.next())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to inspect the SQLite durability level before a trash journal write"),
      previousSynchronous.lastError()));
  }
  const int previousSynchronousMode = previousSynchronous.value(0).toInt();
  previousSynchronous.finish();
  auto synchronous = executeDirectStatement(
    database,
    synchronousAssignment,
    QStringLiteral("Failed to enable %1 for the trash journal").arg(synchronousDescription));
  if (!synchronous) return std::unexpected(synchronous.error());

  QSqlQuery verifySynchronous(database);
  if (!verifySynchronous.exec(QStringLiteral("PRAGMA synchronous")) || !verifySynchronous.next())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to verify trash journal SQLite durability"),
      verifySynchronous.lastError()));
  }
  if (verifySynchronous.value(0).toInt() != kRequiredSynchronousMode)
  {
    return std::unexpected(makeError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("SQLite refused %1 for the trash journal").arg(synchronousDescription)));
  }
  verifySynchronous.finish();

  auto foreignKeys = executeDirectStatement(
    database,
    QStringLiteral("PRAGMA foreign_keys = ON"),
    QStringLiteral("Failed to enable trash journal foreign-key enforcement"));
  if (!foreignKeys) return std::unexpected(foreignKeys.error());

  QSqlQuery verifyForeignKeys(database);
  if (!verifyForeignKeys.exec(QStringLiteral("PRAGMA foreign_keys")) || !verifyForeignKeys.next())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to verify trash journal foreign-key enforcement"),
      verifyForeignKeys.lastError()));
  }
  if (verifyForeignKeys.value(0).toInt() != 1)
  {
    return std::unexpected(makeError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("SQLite refused trash journal foreign-key enforcement")));
  }
#if defined(FSDC_TRASH_JOURNAL_FUZZ_UNSAFE_SYNC) \
  && defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
  // The fuzz target configures each connection once and keeps OFF.
  static_cast<void>(previousSynchronousMode);
  configuredFuzzConnections.insert(database.connectionName());
  return SynchronousModeRestore{};
#else
  if (previousSynchronousMode == kRequiredSynchronousMode) return SynchronousModeRestore{};
  return SynchronousModeRestore(database, previousSynchronousMode);
#endif
}

Result<bool> schemaObjectExists(QSqlDatabase& database, const QString& type, const QString& name)
{
  QSqlQuery query(database);
  query.setForwardOnly(true);
  if (!query.prepare(
        QStringLiteral("SELECT 1 FROM sqlite_schema WHERE type = ? AND name = ? LIMIT 1")))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::PrepareFailed,
      QStringLiteral("Failed to prepare trash schema object lookup"),
      query.lastError()));
  }
  query.bindValue(0, type);
  query.bindValue(1, name);
  if (!query.exec())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to inspect trash schema object '%1'").arg(name),
      query.lastError()));
  }
  return query.next();
}

Result<QString>
  schemaObjectSql(QSqlDatabase& database, const QString& type, const QString& objectName)
{
  QSqlQuery query(database);
  query.setForwardOnly(true);
  if (!query.prepare(QStringLiteral("SELECT sql FROM sqlite_schema WHERE type = ? AND name = ?")))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::PrepareFailed,
      QStringLiteral("Failed to prepare trash schema SQL lookup"),
      query.lastError()));
  }
  query.bindValue(0, type);
  query.bindValue(1, objectName);
  if (!query.exec())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to inspect trash schema object '%1'").arg(objectName),
      query.lastError()));
  }
  if (!query.next() || query.value(0).toString().trimmed().isEmpty())
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptSchema,
      QStringLiteral("Required trash journal schema object '%1' is missing").arg(objectName)));
  }
  return query.value(0).toString();
}

QStringList schemaSqlTokens(const QString& sql)
{
  QStringList tokens;
  qsizetype index = 0;
  while (index < sql.size())
  {
    const QChar character = sql.at(index);
    if (character.isSpace())
    {
      ++index;
      continue;
    }

    if (
      character == QLatin1Char('-') && index + 1 < sql.size()
      && sql.at(index + 1) == QLatin1Char('-'))
    {
      index += 2;
      while (index < sql.size() && sql.at(index) != QLatin1Char('\n')
             && sql.at(index) != QLatin1Char('\r'))
        ++index;
      continue;
    }

    if (
      character == QLatin1Char('/') && index + 1 < sql.size()
      && sql.at(index + 1) == QLatin1Char('*'))
    {
      index += 2;
      while (index + 1 < sql.size()
             && !(sql.at(index) == QLatin1Char('*') && sql.at(index + 1) == QLatin1Char('/')))
        ++index;
      index = std::min(index + 2, sql.size());
      continue;
    }

    if (character == QLatin1Char('\''))
    {
      QString value;
      ++index;
      while (index < sql.size())
      {
        if (sql.at(index) != QLatin1Char('\''))
        {
          value.append(sql.at(index++));
          continue;
        }
        if (index + 1 < sql.size() && sql.at(index + 1) == QLatin1Char('\''))
        {
          value.append(QLatin1Char('\''));
          index += 2;
          continue;
        }
        ++index;
        break;
      }
      tokens.append(QStringLiteral("literal:") + value);
      continue;
    }

    if (
      character == QLatin1Char('"') || character == QLatin1Char('`')
      || character == QLatin1Char('['))
    {
      const QChar closing = character == QLatin1Char('[') ? QLatin1Char(']') : character;
      QString value;
      ++index;
      while (index < sql.size())
      {
        if (sql.at(index) != closing)
        {
          value.append(sql.at(index++));
          continue;
        }
        if (index + 1 < sql.size() && sql.at(index + 1) == closing)
        {
          value.append(closing);
          index += 2;
          continue;
        }
        ++index;
        break;
      }
      tokens.append(QStringLiteral("atom:") + value.toLower());
      continue;
    }

    if (
      character.isLetterOrNumber() || character == QLatin1Char('_')
      || character == QLatin1Char('$'))
    {
      const qsizetype start = index++;
      while (index < sql.size())
      {
        const QChar candidate = sql.at(index);
        if (
          !candidate.isLetterOrNumber() && candidate != QLatin1Char('_')
          && candidate != QLatin1Char('$'))
          break;
        ++index;
      }
      tokens.append(QStringLiteral("atom:") + sql.sliced(start, index - start).toLower());
      continue;
    }

    QString symbol(character);
    if (index + 1 < sql.size())
    {
      const QString pair = sql.sliced(index, 2);
      if (
        pair == QStringLiteral("<>") || pair == QStringLiteral("<=") || pair == QStringLiteral(">=")
        || pair == QStringLiteral("==") || pair == QStringLiteral("!=")
        || pair == QStringLiteral("||"))
      {
        symbol = pair;
        ++index;
      }
    }
    tokens.append(QStringLiteral("symbol:") + symbol);
    ++index;
  }
  return tokens;
}

Result<void> validateTableColumns(
  QSqlDatabase& database, const QString& tableName, const QVector<ColumnSpec>& expected)
{
  QSqlQuery query(database);
  if (!query.exec(QStringLiteral("PRAGMA table_xinfo(%1)").arg(tableName)))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to inspect trash journal table '%1'").arg(tableName),
      query.lastError()));
  }

  QVector<ColumnSpec> actual;
  while (query.next())
  {
    actual.push_back(
      ColumnSpec{
        query.value(1).toString(),
        query.value(2).toString().toUpper(),
        query.value(3).toInt() != 0,
        query.value(5).toInt(),
        query.value(6).toInt()});
  }
  if (query.lastError().isValid())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed while reading trash journal table '%1'").arg(tableName),
      query.lastError()));
  }
  if (actual.size() != expected.size())
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptSchema,
      QStringLiteral("Trash journal table '%1' has %2 columns; expected %3")
        .arg(tableName)
        .arg(actual.size())
        .arg(expected.size())));
  }
  for (qsizetype index = 0; index < expected.size(); ++index)
  {
    const ColumnSpec& wanted = expected.at(index);
    const ColumnSpec& found = actual.at(index);
    if (
      found.name != wanted.name || found.type != wanted.type || found.notNull != wanted.notNull
      || found.primaryKeyPosition != wanted.primaryKeyPosition || found.hidden != wanted.hidden)
    {
      return std::unexpected(makeError(
        ErrorCode::CorruptSchema,
        QStringLiteral("Trash journal table '%1' has an incompatible column at position %2")
          .arg(tableName)
          .arg(index)));
    }
  }
  return {};
}

Result<void> validateCanonicalSchemaObject(
  QSqlDatabase& database,
  const QString& type,
  const QString& objectName,
  const QString& expectedSql)
{
  auto creationSql = schemaObjectSql(database, type, objectName);
  if (!creationSql) return std::unexpected(creationSql.error());
  if (schemaSqlTokens(*creationSql) != schemaSqlTokens(expectedSql))
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptSchema,
      QStringLiteral("Trash journal %1 '%2' has a non-canonical definition")
        .arg(type, objectName)));
  }
  return {};
}

Result<QVector<IndexSpec>> loadTableIndexes(QSqlDatabase& database, const QString& tableName)
{
  QSqlQuery indexList(database);
  if (!indexList.exec(QStringLiteral("PRAGMA index_list(%1)").arg(tableName)))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to inspect indexes for trash journal table '%1'").arg(tableName),
      indexList.lastError()));
  }

  QVector<IndexSpec> indexes;
  while (indexList.next())
  {
    IndexSpec index;
    index.name = indexList.value(1).toString();
    index.unique = indexList.value(2).toInt() != 0;
    index.origin = indexList.value(3).toString();
    index.partial = indexList.value(4).toInt() != 0;
    if (index.name.isEmpty())
    {
      return std::unexpected(makeError(
        ErrorCode::CorruptSchema,
        QStringLiteral("Trash journal table '%1' has an unnamed index").arg(tableName)));
    }

    QSqlQuery columns(database);
    if (!columns.exec(QStringLiteral("PRAGMA index_info(%1)").arg(index.name)))
    {
      return std::unexpected(makeSqlError(
        ErrorCode::ExecutionFailed,
        QStringLiteral("Failed to inspect trash journal index '%1'").arg(index.name),
        columns.lastError()));
    }
    while (columns.next())
    {
      const QString column = columns.value(2).toString();
      if (column.isEmpty())
      {
        return std::unexpected(makeError(
          ErrorCode::CorruptSchema,
          QStringLiteral("Trash journal index '%1' contains an expression").arg(index.name)));
      }
      index.columns.push_back(column);
    }
    if (columns.lastError().isValid())
    {
      return std::unexpected(makeSqlError(
        ErrorCode::ExecutionFailed,
        QStringLiteral("Failed while reading trash journal index '%1'").arg(index.name),
        columns.lastError()));
    }
    indexes.push_back(std::move(index));
  }
  if (indexList.lastError().isValid())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed while reading indexes for trash journal table '%1'").arg(tableName),
      indexList.lastError()));
  }
  return indexes;
}

bool indexMatches(const IndexSpec& actual, const IndexSpec& expected, const QString& tableName)
{
  const bool nameMatches =
    expected.name.isEmpty()
      ? actual.name.startsWith(QStringLiteral("sqlite_autoindex_%1_").arg(tableName))
      : actual.name == expected.name;
  return nameMatches && actual.columns == expected.columns && actual.unique == expected.unique
         && actual.origin == expected.origin && actual.partial == expected.partial;
}

Result<void> validateTableIndexSet(
  QSqlDatabase& database, const QString& tableName, const QVector<IndexSpec>& expected)
{
  auto actual = loadTableIndexes(database, tableName);
  if (!actual) return std::unexpected(actual.error());
  if (actual->size() != expected.size())
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptSchema,
      QStringLiteral("Trash journal table '%1' has %2 indexes; expected %3")
        .arg(tableName)
        .arg(actual->size())
        .arg(expected.size())));
  }

  QVector<bool> matched(actual->size(), false);
  for (const IndexSpec& wanted : expected)
  {
    bool found = false;
    for (qsizetype index = 0; index < actual->size(); ++index)
    {
      if (!matched.at(index) && indexMatches(actual->at(index), wanted, tableName))
      {
        matched[index] = true;
        found = true;
        break;
      }
    }
    if (!found)
    {
      return std::unexpected(makeError(
        ErrorCode::CorruptSchema,
        QStringLiteral("Trash journal table '%1' has an incompatible index set").arg(tableName)));
    }
  }
  return {};
}

Result<void> rejectUnexpectedJournalTriggers(QSqlDatabase& database)
{
  QSqlQuery query(database);
  query.setForwardOnly(true);
  if (!query.exec(QStringLiteral(
        "SELECT name FROM sqlite_schema WHERE type = 'trigger' AND tbl_name IN ("
        "'trash_journal_metadata','trash_operations','trash_items') LIMIT 1")))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to inspect trash journal triggers"),
      query.lastError()));
  }
  if (query.next())
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptSchema,
      QStringLiteral("Trash journal contains unexpected trigger '%1'")
        .arg(query.value(0).toString())));
  }
  return {};
}

Result<void> validateJournalCoreSchemaStructure(QSqlDatabase& database)
{
  const QVector<ColumnSpec> operationColumns{
    {QStringLiteral("operation_id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("state"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("created_at_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("updated_at_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("finished_at_ms"), QStringLiteral("INTEGER"), false, 0},
    {QStringLiteral("error"), QStringLiteral("TEXT"), true, 0},
  };
  const QVector<ColumnSpec> itemColumns{
    {QStringLiteral("item_id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("operation_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("ordinal"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("state"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("original_path"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("staged_path"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("path_key"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("volume_serial"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("expected_sha256"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("error"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("created_at_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("updated_at_ms"), QStringLiteral("INTEGER"), true, 0},
  };

  auto operations =
    validateTableColumns(database, QStringLiteral("trash_operations"), operationColumns);
  if (!operations) return operations;
  auto items = validateTableColumns(database, QStringLiteral("trash_items"), itemColumns);
  if (!items) return items;

  auto operationDefinition = validateCanonicalSchemaObject(
    database,
    QStringLiteral("table"),
    QStringLiteral("trash_operations"),
    operationsTableSql(false));
  if (!operationDefinition) return operationDefinition;
  auto itemDefinition = validateCanonicalSchemaObject(
    database, QStringLiteral("table"), QStringLiteral("trash_items"), itemsTableSql(false));
  if (!itemDefinition) return itemDefinition;

  const QVector<IndexSpec> operationIndexes{
    {QStringLiteral("idx_trash_operations_incomplete"),
     {QStringLiteral("finished_at_ms"), QStringLiteral("operation_id")},
     false,
     QStringLiteral("c"),
     false},
  };
  auto operationIndexSet =
    validateTableIndexSet(database, QStringLiteral("trash_operations"), operationIndexes);
  if (!operationIndexSet) return operationIndexSet;
  auto operationIndexDefinition = validateCanonicalSchemaObject(
    database,
    QStringLiteral("index"),
    QStringLiteral("idx_trash_operations_incomplete"),
    incompleteOperationsIndexSql(false));
  if (!operationIndexDefinition) return operationIndexDefinition;

  const QVector<IndexSpec> itemIndexes{
    {QString(),
     {QStringLiteral("operation_id"), QStringLiteral("ordinal")},
     true,
     QStringLiteral("u"),
     false},
    {QString(),
     {QStringLiteral("operation_id"), QStringLiteral("path_key")},
     true,
     QStringLiteral("u"),
     false},
    {QStringLiteral("idx_trash_items_operation_state"),
     {QStringLiteral("operation_id"), QStringLiteral("state"), QStringLiteral("ordinal")},
     false,
     QStringLiteral("c"),
     false},
  };
  auto itemIndexSet = validateTableIndexSet(database, QStringLiteral("trash_items"), itemIndexes);
  if (!itemIndexSet) return itemIndexSet;
  auto itemIndexDefinition = validateCanonicalSchemaObject(
    database,
    QStringLiteral("index"),
    QStringLiteral("idx_trash_items_operation_state"),
    operationStateItemsIndexSql(false));
  if (!itemIndexDefinition) return itemIndexDefinition;

  QSqlQuery foreignKeyCheck(database);
  if (!foreignKeyCheck.exec(QStringLiteral("PRAGMA foreign_key_check(trash_items)")))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to validate trash journal foreign keys"),
      foreignKeyCheck.lastError()));
  }
  if (foreignKeyCheck.next())
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptSchema,
      QStringLiteral("Trash journal contains an orphaned foreign-key record")));
  }
  return rejectUnexpectedJournalTriggers(database);
}

Result<void> validateJournalSchemaStructure(QSqlDatabase& database)
{
  const QVector<ColumnSpec> metadataColumns{
    {QStringLiteral("singleton"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("schema_version"), QStringLiteral("INTEGER"), true, 0},
  };
  auto metadata =
    validateTableColumns(database, QStringLiteral("trash_journal_metadata"), metadataColumns);
  if (!metadata) return metadata;
  auto metadataDefinition = validateCanonicalSchemaObject(
    database,
    QStringLiteral("table"),
    QStringLiteral("trash_journal_metadata"),
    metadataTableSql(false));
  if (!metadataDefinition) return metadataDefinition;
  auto metadataIndexes =
    validateTableIndexSet(database, QStringLiteral("trash_journal_metadata"), {});
  if (!metadataIndexes) return metadataIndexes;
  return validateJournalCoreSchemaStructure(database);
}

Result<std::optional<int>> loadJournalSchemaVersion(QSqlDatabase& database)
{
  auto exists =
    schemaObjectExists(database, QStringLiteral("table"), QStringLiteral("trash_journal_metadata"));
  if (!exists) return std::unexpected(exists.error());
  if (!*exists) return std::optional<int>{};

  const QVector<ColumnSpec> metadataColumns{
    {QStringLiteral("singleton"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("schema_version"), QStringLiteral("INTEGER"), true, 0},
  };
  auto metadata =
    validateTableColumns(database, QStringLiteral("trash_journal_metadata"), metadataColumns);
  if (!metadata) return std::unexpected(metadata.error());

  QSqlQuery query(database);
  query.setForwardOnly(true);
  if (!query.exec(QStringLiteral(
        "SELECT singleton, schema_version FROM trash_journal_metadata ORDER BY singleton")))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to load trash journal schema version"),
      query.lastError()));
  }
  if (!query.next() || query.value(0).toInt() != 1)
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptSchema,
      QStringLiteral("Trash journal schema metadata is missing its singleton row")));
  }
  const int version = query.value(1).toInt();
  if (query.next())
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptSchema,
      QStringLiteral("Trash journal schema metadata contains multiple rows")));
  }
  return std::optional<int>{version};
}

Result<void> beginTransaction(QSqlDatabase& database, const QString& context)
{
  if (database.transaction()) return {};

  return std::unexpected(makeSqlError(ErrorCode::TransactionFailed, context, database.lastError()));
}

Result<void> commitTransaction(QSqlDatabase& database, const QString& context)
{
  if (database.commit()) return {};

  return std::unexpected(appendRollbackFailure(
    database, makeSqlError(ErrorCode::CommitFailed, context, database.lastError())));
}

Result<void>
  executePreparedStatement(QSqlDatabase& database, const QString& sql, const QString& context)
{
  QSqlQuery query(database);
  if (!query.prepare(sql))
  {
    return std::unexpected(makeSqlError(ErrorCode::PrepareFailed, context, query.lastError()));
  }

  if (!query.exec())
  {
    return std::unexpected(makeSqlError(ErrorCode::ExecutionFailed, context, query.lastError()));
  }

  return {};
}

Result<void> reopenInconsistentTerminalOperations(QSqlDatabase& database)
{
  // Older journals could hide recoverable children behind a terminal operation
  // marker. Preserve all durable state and error text, but clear the marker when
  // the children do not satisfy that operation state's exact invariant. A
  // historical Failed operation is terminal only when every child is already
  // reconciled or rolled back; otherwise its recovery decision remains visible.
  return executePreparedStatement(
    database,
    QStringLiteral(
      "UPDATE trash_operations "
      "SET finished_at_ms = NULL "
      "WHERE finished_at_ms IS NOT NULL AND ("
      "state IN ('pending','staged') "
      "OR NOT EXISTS ("
      "SELECT 1 FROM trash_items "
      "WHERE trash_items.operation_id = trash_operations.operation_id"
      ") "
      "OR (state = 'moved' AND EXISTS ("
      "SELECT 1 FROM trash_items "
      "WHERE trash_items.operation_id = trash_operations.operation_id "
      "AND trash_items.state <> 'moved'"
      ")) "
      "OR (state = 'reconciled' AND EXISTS ("
      "SELECT 1 FROM trash_items "
      "WHERE trash_items.operation_id = trash_operations.operation_id "
      "AND trash_items.state NOT IN ('reconciled','rolled_back')"
      ")) "
      "OR (state = 'rolled_back' AND EXISTS ("
      "SELECT 1 FROM trash_items "
      "WHERE trash_items.operation_id = trash_operations.operation_id "
      "AND trash_items.state <> 'rolled_back'"
      ")) "
      "OR (state = 'failed' AND EXISTS ("
      "SELECT 1 FROM trash_items "
      "WHERE trash_items.operation_id = trash_operations.operation_id "
      "AND trash_items.state NOT IN ('reconciled','rolled_back')"
      "))"
      ")"),
    QStringLiteral("Failed to reopen inconsistent terminal trash operations"));
}

QString operationStateName(const OperationState state)
{
  switch (state)
  {
    case OperationState::Pending:
      return QStringLiteral("pending");
    case OperationState::Staged:
      return QStringLiteral("staged");
    case OperationState::Moved:
      return QStringLiteral("moved");
    case OperationState::Reconciled:
      return QStringLiteral("reconciled");
    case OperationState::RolledBack:
      return QStringLiteral("rolled_back");
    case OperationState::Failed:
      return QStringLiteral("failed");
  }

  return {};
}

QString itemStateName(const ItemState state)
{
  switch (state)
  {
    case ItemState::Pending:
      return QStringLiteral("pending");
    case ItemState::Staged:
      return QStringLiteral("staged");
    case ItemState::Moved:
      return QStringLiteral("moved");
    case ItemState::Reconciled:
      return QStringLiteral("reconciled");
    case ItemState::RolledBack:
      return QStringLiteral("rolled_back");
    case ItemState::Failed:
      return QStringLiteral("failed");
  }

  return {};
}

Result<OperationState> parseOperationState(const QString& value)
{
  if (value == QStringLiteral("pending")) return OperationState::Pending;
  if (value == QStringLiteral("staged")) return OperationState::Staged;
  if (value == QStringLiteral("moved")) return OperationState::Moved;
  if (value == QStringLiteral("reconciled")) return OperationState::Reconciled;
  if (value == QStringLiteral("rolled_back")) return OperationState::RolledBack;
  if (value == QStringLiteral("failed")) return OperationState::Failed;

  return std::unexpected(makeError(
    ErrorCode::CorruptRecord, QStringLiteral("Unknown trash operation state '%1'").arg(value)));
}

Result<ItemState> parseItemState(const QString& value)
{
  if (value == QStringLiteral("pending")) return ItemState::Pending;
  if (value == QStringLiteral("staged")) return ItemState::Staged;
  if (value == QStringLiteral("moved")) return ItemState::Moved;
  if (value == QStringLiteral("reconciled")) return ItemState::Reconciled;
  if (value == QStringLiteral("rolled_back")) return ItemState::RolledBack;
  if (value == QStringLiteral("failed")) return ItemState::Failed;

  return std::unexpected(makeError(
    ErrorCode::CorruptRecord, QStringLiteral("Unknown trash item state '%1'").arg(value)));
}

Result<OperationRecord> operationRecordFromCurrentRow(const QSqlQuery& query)
{
  auto state = parseOperationState(query.value(1).toString());
  if (!state) return std::unexpected(state.error());

  OperationRecord record;
  record.operationId = query.value(0).toLongLong();
  record.state = *state;
  record.createdAtMs = query.value(2).toLongLong();
  record.updatedAtMs = query.value(3).toLongLong();
  if (!query.value(4).isNull()) record.finishedAtMs = query.value(4).toLongLong();
  record.error = query.value(5).toString();

  if (record.operationId <= 0)
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptRecord, QStringLiteral("Trash operation has an invalid identifier")));
  }

  return record;
}

Result<ItemRecord> itemRecordFromCurrentRow(const QSqlQuery& query)
{
  auto state = parseItemState(query.value(3).toString());
  if (!state) return std::unexpected(state.error());

  quint64 volumeSerial = 0;
  if (!dedup::volumeSerialFromBytes(query.value(7).toByteArray(), &volumeSerial))
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptRecord, QStringLiteral("Trash item has an invalid volume serial")));
  }

  ItemRecord record;
  record.itemId = query.value(0).toLongLong();
  record.operationId = query.value(1).toLongLong();
  record.ordinal = query.value(2).toLongLong();
  record.state = *state;
  record.originalPath = query.value(4).toString();
  record.stagedPath = query.value(5).toString();
  record.pathKey = query.value(6).toString();
  record.volumeSerial = volumeSerial;
  record.fileId = query.value(8).toByteArray();
  record.expectedSha256 = query.value(9).toByteArray();
  record.error = query.value(10).toString();
  record.createdAtMs = query.value(11).toLongLong();
  record.updatedAtMs = query.value(12).toLongLong();

  if (
    record.itemId <= 0 || record.operationId <= 0 || record.ordinal < 0
    || record.originalPath.isEmpty() || record.pathKey.isEmpty()
    || record.fileId.size() != kFileIdSize || record.expectedSha256.size() != kSha256Size)
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptRecord,
      QStringLiteral("Trash item contains invalid durable identity data")));
  }

  return record;
}

Result<OperationRecord> selectOperation(QSqlDatabase& database, const qint64 operationId)
{
  QSqlQuery query(database);
  query.setForwardOnly(true);
  if (!query.prepare(QStringLiteral(
        "SELECT operation_id, state, created_at_ms, updated_at_ms, finished_at_ms, error "
        "FROM trash_operations WHERE operation_id = ?")))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::PrepareFailed,
      QStringLiteral("Failed to prepare trash operation lookup"),
      query.lastError()));
  }

  query.bindValue(0, operationId);
  if (!query.exec())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to load trash operation"),
      query.lastError()));
  }

  if (!query.next())
  {
    if (query.lastError().isValid())
    {
      return std::unexpected(makeSqlError(
        ErrorCode::ExecutionFailed,
        QStringLiteral("Failed while reading trash operation"),
        query.lastError()));
    }

    return std::unexpected(makeError(
      ErrorCode::NotFound, QStringLiteral("Trash operation %1 was not found").arg(operationId)));
  }

  return operationRecordFromCurrentRow(query);
}

Result<QVector<ItemStateSnapshot>>
  loadOperationItemStates(QSqlDatabase& database, const qint64 operationId)
{
  QSqlQuery query(database);
  query.setForwardOnly(true);
  if (!query.prepare(QStringLiteral(
        "SELECT state, error FROM trash_items WHERE operation_id = ? ORDER BY ordinal")))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::PrepareFailed,
      QStringLiteral("Failed to prepare trash item state lookup"),
      query.lastError()));
  }

  query.bindValue(0, operationId);
  if (!query.exec())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to load trash item states"),
      query.lastError()));
  }

  QVector<ItemStateSnapshot> states;
  while (query.next())
  {
    auto state = parseItemState(query.value(0).toString());
    if (!state) return std::unexpected(state.error());
    states.append(ItemStateSnapshot{*state, query.value(1).toString()});
  }

  if (query.lastError().isValid())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed while reading trash item states"),
      query.lastError()));
  }

  if (states.isEmpty())
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptRecord,
      QStringLiteral("Trash operation %1 has no items").arg(operationId)));
  }

  return states;
}

bool isCompletedItemState(const ItemState state)
{
  return state == ItemState::Reconciled || state == ItemState::RolledBack;
}

bool isAllowedItemTransition(const ItemState from, const ItemState to)
{
  if (from == to) return true;

  switch (from)
  {
    case ItemState::Pending:
      return to == ItemState::Staged || to == ItemState::Moved || to == ItemState::Reconciled
             || to == ItemState::RolledBack || to == ItemState::Failed;
    case ItemState::Staged:
      return to == ItemState::Moved || to == ItemState::Reconciled || to == ItemState::RolledBack
             || to == ItemState::Failed;
    case ItemState::Moved:
      return to == ItemState::Reconciled || to == ItemState::RolledBack || to == ItemState::Failed;
    case ItemState::Failed:
      return to == ItemState::Staged || to == ItemState::Moved || to == ItemState::Reconciled
             || to == ItemState::RolledBack;
    case ItemState::Reconciled:
    case ItemState::RolledBack:
      return false;
  }

  return false;
}

bool isFinishState(const OperationState state)
{
  return state == OperationState::Moved || state == OperationState::Reconciled
         || state == OperationState::RolledBack;
}

Result<void>
  validateFinishState(const OperationState finalState, const QVector<ItemStateSnapshot>& states)
{
  for (const ItemStateSnapshot& snapshot : states)
  {
    if (finalState == OperationState::Moved && snapshot.state != ItemState::Moved)
    {
      return std::unexpected(makeError(
        ErrorCode::InvalidState,
        QStringLiteral("A moved operation requires every item to be moved")));
    }
    if (finalState == OperationState::Reconciled && !isCompletedItemState(snapshot.state))
    {
      return std::unexpected(makeError(
        ErrorCode::InvalidState,
        QStringLiteral(
          "A reconciled operation requires every item to be reconciled or rolled back")));
    }
    if (finalState == OperationState::RolledBack && snapshot.state != ItemState::RolledBack)
    {
      return std::unexpected(makeError(
        ErrorCode::InvalidState,
        QStringLiteral("A rolled-back operation requires every item to be rolled back")));
    }
  }

  return {};
}

QString callbackFailureText(const Error& error)
{
  const QString detail = error.message.trimmed();
  return detail.isEmpty()
           ? QStringLiteral("Filesystem reconciliation callback failed")
           : QStringLiteral("Filesystem reconciliation callback failed: %1").arg(detail);
}

}  // namespace

TrashJournal::Result<void> TrashJournal::ensureSchema(QSqlDatabase& database)
{
  auto ready = ensureDatabaseReady(database);
  if (!ready) return std::unexpected(ready.error());

  auto durability = configureSafetyCriticalDurability(database);
  if (!durability) return std::unexpected(durability.error());

  auto existingVersion = loadJournalSchemaVersion(database);
  if (!existingVersion) return std::unexpected(existingVersion.error());
  if (existingVersion->has_value() && **existingVersion != schemaVersion())
  {
    return std::unexpected(makeError(
      ErrorCode::UnsupportedSchemaVersion,
      QStringLiteral("Trash journal schema version %1 is unsupported; expected %2")
        .arg(**existingVersion)
        .arg(schemaVersion())));
  }
  if (existingVersion->has_value())
  {
    // A versioned journal is immutable infrastructure. Missing or altered
    // objects are corruption, not an invitation to silently repair the schema.
    auto transaction = beginTransaction(
      database, QStringLiteral("Failed to begin versioned trash schema validation"));
    if (!transaction) return std::unexpected(transaction.error());

    auto validated = validateJournalSchemaStructure(database);
    if (!validated) return failAndRollback<void>(database, validated.error());
    auto reopened = reopenInconsistentTerminalOperations(database);
    if (!reopened) return failAndRollback<void>(database, reopened.error());
    return commitTransaction(
      database, QStringLiteral("Failed to commit versioned trash schema validation"));
  }

  // An unversioned journal layout is adopted in place.  The confirmed clean
  // reset opens the journal of the cache it replaces through this path, and
  // the Recycle Bin recovery records must survive that reset intact.
  const auto operationsExist =
    schemaObjectExists(database, QStringLiteral("table"), QStringLiteral("trash_operations"));
  const auto itemsExist =
    schemaObjectExists(database, QStringLiteral("table"), QStringLiteral("trash_items"));
  const auto operationIndexExists = schemaObjectExists(
    database, QStringLiteral("index"), QStringLiteral("idx_trash_operations_incomplete"));
  const auto itemIndexExists = schemaObjectExists(
    database, QStringLiteral("index"), QStringLiteral("idx_trash_items_operation_state"));
  if (!operationsExist) return std::unexpected(operationsExist.error());
  if (!itemsExist) return std::unexpected(itemsExist.error());
  if (!operationIndexExists) return std::unexpected(operationIndexExists.error());
  if (!itemIndexExists) return std::unexpected(itemIndexExists.error());
  const bool anyUnversionedObject =
    *operationsExist || *itemsExist || *operationIndexExists || *itemIndexExists;
  const bool completeUnversionedLayout =
    *operationsExist && *itemsExist && *operationIndexExists && *itemIndexExists;
  if (anyUnversionedObject && !completeUnversionedLayout)
  {
    return std::unexpected(makeError(
      ErrorCode::CorruptSchema,
      QStringLiteral("The unversioned trash journal schema is incomplete")));
  }
  if (completeUnversionedLayout)
  {
    auto unversionedValid = validateJournalCoreSchemaStructure(database);
    if (!unversionedValid) return std::unexpected(unversionedValid.error());
  }

  auto transaction =
    beginTransaction(database, QStringLiteral("Failed to begin trash schema transaction"));
  if (!transaction) return std::unexpected(transaction.error());

  const QStringList statements{
    metadataTableSql(true),
    operationsTableSql(true),
    itemsTableSql(true),
    incompleteOperationsIndexSql(true),
    operationStateItemsIndexSql(true),
  };

  for (qsizetype index = 0; index < statements.size(); ++index)
  {
    auto executed = executePreparedStatement(
      database,
      statements.at(index),
      QStringLiteral("Failed to create trash journal schema object %1").arg(index + 1));
    if (!executed) return failAndRollback<void>(database, executed.error());
  }

  if (completeUnversionedLayout)
  {
    auto reopened = reopenInconsistentTerminalOperations(database);
    if (!reopened) return failAndRollback<void>(database, reopened.error());
  }

  if (!existingVersion->has_value())
  {
    auto inserted = executePreparedStatement(
      database,
      QStringLiteral("INSERT INTO trash_journal_metadata(singleton, schema_version) VALUES(1, 1)"),
      QStringLiteral("Failed to adopt the versioned trash journal schema"));
    if (!inserted) return failAndRollback<void>(database, inserted.error());
  }

  auto validated = validateJournalSchemaStructure(database);
  if (!validated) return failAndRollback<void>(database, validated.error());

  return commitTransaction(database, QStringLiteral("Failed to commit trash schema transaction"));
}

TrashJournal::Result<TrashJournal::BegunOperation>
  TrashJournal::beginOperation(QSqlDatabase& database, const QVector<ItemInput>& items)
{
  auto ready = ensureDatabaseReady(database);
  if (!ready) return std::unexpected(ready.error());
  auto durability = configureSafetyCriticalDurability(database);
  if (!durability) return std::unexpected(durability.error());

  if (items.isEmpty())
  {
    return std::unexpected(makeError(
      ErrorCode::InvalidArgument, QStringLiteral("A trash operation requires at least one item")));
  }

  QSet<QString> pathKeys;
  for (qsizetype index = 0; index < items.size(); ++index)
  {
    const ItemInput& item = items.at(index);
    const QString itemContext = QStringLiteral("Trash item %1").arg(index);
    if (item.originalPath.isEmpty())
    {
      return std::unexpected(makeError(
        ErrorCode::InvalidArgument, itemContext + QStringLiteral(" has an empty original path")));
    }
    if (item.pathKey.isEmpty())
    {
      return std::unexpected(makeError(
        ErrorCode::InvalidArgument, itemContext + QStringLiteral(" has an empty path key")));
    }
    if (item.fileId.size() != kFileIdSize)
    {
      return std::unexpected(makeError(
        ErrorCode::InvalidArgument, itemContext + QStringLiteral(" requires a 16-byte file ID")));
    }
    if (item.expectedSha256.size() != kSha256Size)
    {
      return std::unexpected(makeError(
        ErrorCode::InvalidArgument,
        itemContext + QStringLiteral(" requires a 32-byte SHA-256 digest")));
    }
    if (pathKeys.contains(item.pathKey))
    {
      return std::unexpected(makeError(
        ErrorCode::InvalidArgument,
        itemContext + QStringLiteral(" duplicates path key '") + item.pathKey + QLatin1Char('\'')));
    }
    pathKeys.insert(item.pathKey);
  }

  auto transaction = beginTransaction(database, QStringLiteral("Failed to begin trash operation"));
  if (!transaction) return std::unexpected(transaction.error());

  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  QSqlQuery insertOperation(database);
  if (!insertOperation.prepare(QStringLiteral(
        "INSERT INTO trash_operations(state, created_at_ms, updated_at_ms, error) "
        "VALUES(?, ?, ?, ?)")))
  {
    return failAndRollback<BegunOperation>(
      database,
      makeSqlError(
        ErrorCode::PrepareFailed,
        QStringLiteral("Failed to prepare trash operation insert"),
        insertOperation.lastError()));
  }

  insertOperation.bindValue(0, operationStateName(OperationState::Pending));
  insertOperation.bindValue(1, now);
  insertOperation.bindValue(2, now);
  insertOperation.bindValue(3, QStringLiteral(""));
  if (!insertOperation.exec())
  {
    return failAndRollback<BegunOperation>(
      database,
      makeSqlError(
        ErrorCode::ExecutionFailed,
        QStringLiteral("Failed to insert trash operation"),
        insertOperation.lastError()));
  }

  bool operationIdOk = false;
  const qint64 operationId = insertOperation.lastInsertId().toLongLong(&operationIdOk);
  if (!operationIdOk || operationId <= 0)
  {
    return failAndRollback<BegunOperation>(
      database,
      makeError(
        ErrorCode::ExecutionFailed,
        QStringLiteral("The database did not return a trash operation identifier")));
  }

  QSqlQuery insertItem(database);
  if (!insertItem.prepare(QStringLiteral(
        "INSERT INTO trash_items("
        "operation_id, ordinal, state, original_path, staged_path, path_key, volume_serial, "
        "file_id, expected_sha256, error, created_at_ms, updated_at_ms"
        ") VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)")))
  {
    return failAndRollback<BegunOperation>(
      database,
      makeSqlError(
        ErrorCode::PrepareFailed,
        QStringLiteral("Failed to prepare trash item insert"),
        insertItem.lastError()));
  }

  BegunOperation begun;
  begun.operation =
    OperationRecord{operationId, OperationState::Pending, now, now, std::nullopt, {}};
  begun.items.reserve(items.size());

  for (qsizetype index = 0; index < items.size(); ++index)
  {
    const ItemInput& input = items.at(index);
    insertItem.bindValue(0, operationId);
    insertItem.bindValue(1, static_cast<qint64>(index));
    insertItem.bindValue(2, itemStateName(ItemState::Pending));
    insertItem.bindValue(3, input.originalPath);
    insertItem.bindValue(4, QStringLiteral(""));
    insertItem.bindValue(5, input.pathKey);
    insertItem.bindValue(6, dedup::volumeSerialBytes(input.volumeSerial));
    insertItem.bindValue(7, input.fileId);
    insertItem.bindValue(8, input.expectedSha256);
    insertItem.bindValue(9, QStringLiteral(""));
    insertItem.bindValue(10, now);
    insertItem.bindValue(11, now);

    if (!insertItem.exec())
    {
      return failAndRollback<BegunOperation>(
        database,
        makeSqlError(
          ErrorCode::ExecutionFailed,
          QStringLiteral("Failed to insert trash item %1").arg(index),
          insertItem.lastError()));
    }

    bool itemIdOk = false;
    const qint64 itemId = insertItem.lastInsertId().toLongLong(&itemIdOk);
    if (!itemIdOk || itemId <= 0)
    {
      return failAndRollback<BegunOperation>(
        database,
        makeError(
          ErrorCode::ExecutionFailed,
          QStringLiteral("The database did not return an identifier for trash item %1")
            .arg(index)));
    }

    ItemRecord record;
    record.itemId = itemId;
    record.operationId = operationId;
    record.ordinal = static_cast<qint64>(index);
    record.state = ItemState::Pending;
    record.originalPath = input.originalPath;
    record.pathKey = input.pathKey;
    record.volumeSerial = input.volumeSerial;
    record.fileId = input.fileId;
    record.expectedSha256 = input.expectedSha256;
    record.createdAtMs = now;
    record.updatedAtMs = now;
    begun.items.append(std::move(record));
    insertItem.finish();
  }

  auto committed = commitTransaction(database, QStringLiteral("Failed to commit trash operation"));
  if (!committed) return std::unexpected(committed.error());
  return begun;
}

namespace {

Result<void> validateItemUpdateArguments(const TrashJournal::ItemUpdate& update)
{
  if (update.itemId <= 0)
  {
    return std::unexpected(
      makeError(ErrorCode::InvalidArgument, QStringLiteral("Trash item ID must be positive")));
  }
  if (itemStateName(update.state).isEmpty())
  {
    return std::unexpected(
      makeError(ErrorCode::InvalidArgument, QStringLiteral("Trash item state is invalid")));
  }
  return {};
}

// Applies one validated item update inside the caller's open transaction.
// Every failure rolls back that whole transaction.
Result<ItemRecord>
  applyItemUpdateInTransaction(QSqlDatabase& database, const TrashJournal::ItemUpdate& update)
{
  QSqlQuery selectItem(database);
  selectItem.setForwardOnly(true);
  if (!selectItem.prepare(QStringLiteral(
        "SELECT i.item_id, i.operation_id, i.ordinal, i.state, i.original_path, i.staged_path, "
        "i.path_key, i.volume_serial, i.file_id, i.expected_sha256, i.error, i.created_at_ms, "
        "i.updated_at_ms, o.finished_at_ms "
        "FROM trash_items i JOIN trash_operations o ON o.operation_id = i.operation_id "
        "WHERE i.item_id = ?")))
  {
    return failAndRollback<ItemRecord>(
      database,
      makeSqlError(
        ErrorCode::PrepareFailed,
        QStringLiteral("Failed to prepare trash item lookup"),
        selectItem.lastError()));
  }

  selectItem.bindValue(0, update.itemId);
  if (!selectItem.exec())
  {
    return failAndRollback<ItemRecord>(
      database,
      makeSqlError(
        ErrorCode::ExecutionFailed,
        QStringLiteral("Failed to load trash item"),
        selectItem.lastError()));
  }
  if (!selectItem.next())
  {
    const QSqlError sqlError = selectItem.lastError();
    selectItem.finish();
    if (sqlError.isValid())
    {
      return failAndRollback<ItemRecord>(
        database,
        makeSqlError(
          ErrorCode::ExecutionFailed, QStringLiteral("Failed while reading trash item"), sqlError));
    }
    return failAndRollback<ItemRecord>(
      database,
      makeError(
        ErrorCode::NotFound, QStringLiteral("Trash item %1 was not found").arg(update.itemId)));
  }

  auto loaded = itemRecordFromCurrentRow(selectItem);
  const bool operationFinished = !selectItem.value(13).isNull();
  selectItem.finish();
  if (!loaded) return failAndRollback<ItemRecord>(database, loaded.error());

  ItemRecord record = *loaded;
  if (operationFinished)
  {
    return failAndRollback<ItemRecord>(
      database,
      makeError(
        ErrorCode::InvalidState,
        QStringLiteral("Cannot update an item in a finished trash operation")));
  }

  const QString stagedPath = update.stagedPath.has_value() ? *update.stagedPath : record.stagedPath;
  const QByteArray fileId = update.fileId.has_value() ? *update.fileId : record.fileId;
  if (fileId.size() != 16)
  {
    return failAndRollback<ItemRecord>(
      database,
      makeError(
        ErrorCode::InvalidArgument, QStringLiteral("Updated trash item file ID must be 16 bytes")));
  }
  if (!isAllowedItemTransition(record.state, update.state))
  {
    return failAndRollback<ItemRecord>(
      database,
      makeError(
        ErrorCode::InvalidState,
        QStringLiteral("Invalid trash item transition from %1 to %2")
          .arg(itemStateName(record.state), itemStateName(update.state))));
  }
  if (
    (update.state == ItemState::Staged || update.state == ItemState::Moved) && stagedPath.isEmpty())
  {
    return failAndRollback<ItemRecord>(
      database,
      makeError(
        ErrorCode::InvalidArgument,
        QStringLiteral("Staged and moved trash items require a staged path")));
  }
  if (update.state == ItemState::Failed && update.error.isEmpty())
  {
    return failAndRollback<ItemRecord>(
      database,
      makeError(
        ErrorCode::InvalidArgument, QStringLiteral("Failed trash items require an error message")));
  }

  if (isCompletedItemState(record.state))
  {
    if (
      record.state != update.state || record.stagedPath != stagedPath || record.fileId != fileId
      || record.error != update.error)
    {
      return failAndRollback<ItemRecord>(
        database,
        makeError(ErrorCode::InvalidState, QStringLiteral("Completed trash items are immutable")));
    }
    return record;
  }

  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  QSqlQuery updateQuery(database);
  if (!updateQuery.prepare(QStringLiteral(
        "UPDATE trash_items SET staged_path = ?, file_id = ?, state = ?, error = ?, "
        "updated_at_ms = ? "
        "WHERE item_id = ? AND state = ?")))
  {
    return failAndRollback<ItemRecord>(
      database,
      makeSqlError(
        ErrorCode::PrepareFailed,
        QStringLiteral("Failed to prepare trash item update"),
        updateQuery.lastError()));
  }

  updateQuery.bindValue(0, nonNullText(stagedPath));
  updateQuery.bindValue(1, fileId);
  updateQuery.bindValue(2, itemStateName(update.state));
  updateQuery.bindValue(3, nonNullText(update.error));
  updateQuery.bindValue(4, now);
  updateQuery.bindValue(5, update.itemId);
  updateQuery.bindValue(6, itemStateName(record.state));
  if (!updateQuery.exec())
  {
    return failAndRollback<ItemRecord>(
      database,
      makeSqlError(
        ErrorCode::ExecutionFailed,
        QStringLiteral("Failed to update trash item"),
        updateQuery.lastError()));
  }
  if (updateQuery.numRowsAffected() != 1)
  {
    return failAndRollback<ItemRecord>(
      database,
      makeError(ErrorCode::InvalidState, QStringLiteral("Trash item was changed concurrently")));
  }

  QSqlQuery touchOperation(database);
  if (!touchOperation.prepare(QStringLiteral(
        "UPDATE trash_operations SET updated_at_ms = ? "
        "WHERE operation_id = ? AND finished_at_ms IS NULL")))
  {
    return failAndRollback<ItemRecord>(
      database,
      makeSqlError(
        ErrorCode::PrepareFailed,
        QStringLiteral("Failed to prepare trash operation timestamp update"),
        touchOperation.lastError()));
  }
  touchOperation.bindValue(0, now);
  touchOperation.bindValue(1, record.operationId);
  if (!touchOperation.exec() || touchOperation.numRowsAffected() != 1)
  {
    return failAndRollback<ItemRecord>(
      database,
      makeSqlError(
        ErrorCode::ExecutionFailed,
        QStringLiteral("Failed to update trash operation timestamp"),
        touchOperation.lastError()));
  }

  record.state = update.state;
  record.stagedPath = stagedPath;
  record.fileId = fileId;
  record.error = update.error;
  record.updatedAtMs = now;
  return record;
}

}  // namespace

TrashJournal::Result<TrashJournal::ItemRecord>
  TrashJournal::updateItem(QSqlDatabase& database, const ItemUpdate& update)
{
  auto ready = ensureDatabaseReady(database);
  if (!ready) return std::unexpected(ready.error());
  auto durability = configureSafetyCriticalDurability(database);
  if (!durability) return std::unexpected(durability.error());
  auto valid = validateItemUpdateArguments(update);
  if (!valid) return std::unexpected(valid.error());

  auto transaction =
    beginTransaction(database, QStringLiteral("Failed to begin trash item update"));
  if (!transaction) return std::unexpected(transaction.error());
  auto applied = applyItemUpdateInTransaction(database, update);
  if (!applied) return applied;
  auto committed =
    commitTransaction(database, QStringLiteral("Failed to commit trash item update"));
  if (!committed) return std::unexpected(committed.error());
  return applied;
}

TrashJournal::Result<QVector<TrashJournal::ItemRecord>>
  TrashJournal::updateItems(QSqlDatabase& database, const QVector<ItemUpdate>& updates)
{
  auto ready = ensureDatabaseReady(database);
  if (!ready) return std::unexpected(ready.error());
  auto durability = configureSafetyCriticalDurability(database);
  if (!durability) return std::unexpected(durability.error());
  for (const ItemUpdate& update : updates)
  {
    auto valid = validateItemUpdateArguments(update);
    if (!valid) return std::unexpected(valid.error());
  }
  QVector<ItemRecord> records;
  if (updates.isEmpty()) return records;
  records.reserve(updates.size());

  auto transaction =
    beginTransaction(database, QStringLiteral("Failed to begin trash item batch update"));
  if (!transaction) return std::unexpected(transaction.error());
  for (const ItemUpdate& update : updates)
  {
    auto applied = applyItemUpdateInTransaction(database, update);
    if (!applied) return std::unexpected(applied.error());
    records.push_back(std::move(*applied));
  }
  auto committed =
    commitTransaction(database, QStringLiteral("Failed to commit trash item batch update"));
  if (!committed) return std::unexpected(committed.error());
  return records;
}

TrashJournal::Result<TrashJournal::OperationRecord> TrashJournal::finishOperation(
  QSqlDatabase& database, const qint64 operationId, const OperationState finalState, QString error)
{
  auto ready = ensureDatabaseReady(database);
  if (!ready) return std::unexpected(ready.error());
  auto durability = configureSafetyCriticalDurability(database);
  if (!durability) return std::unexpected(durability.error());
  if (operationId <= 0)
  {
    return std::unexpected(
      makeError(ErrorCode::InvalidArgument, QStringLiteral("Trash operation ID must be positive")));
  }
  if (finalState == OperationState::Failed)
  {
    return std::unexpected(makeError(
      ErrorCode::InvalidState,
      QStringLiteral(
        "A failed trash item remains recoverable; its operation must remain unfinished")));
  }
  if (!isFinishState(finalState))
  {
    return std::unexpected(makeError(
      ErrorCode::InvalidArgument,
      QStringLiteral("A trash operation can finish only as moved, reconciled, or rolled_back")));
  }

  auto transaction =
    beginTransaction(database, QStringLiteral("Failed to begin trash operation finish"));
  if (!transaction) return std::unexpected(transaction.error());

  auto operation = selectOperation(database, operationId);
  if (!operation) return failAndRollback<OperationRecord>(database, operation.error());

  if (operation->finishedAtMs.has_value() && operation->state != finalState)
  {
    return failAndRollback<OperationRecord>(
      database,
      makeError(
        ErrorCode::InvalidState,
        QStringLiteral("Trash operation %1 already finished as %2")
          .arg(operationId)
          .arg(operationStateName(operation->state))));
  }

  auto states = loadOperationItemStates(database, operationId);
  if (!states) return failAndRollback<OperationRecord>(database, states.error());
  auto validState = validateFinishState(finalState, *states);
  if (!validState) return failAndRollback<OperationRecord>(database, validState.error());

  if (operation->finishedAtMs.has_value())
  {
    auto committed =
      commitTransaction(database, QStringLiteral("Failed to close operation lookup"));
    if (!committed) return std::unexpected(committed.error());
    return *operation;
  }

  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  QSqlQuery query(database);
  if (!query.prepare(QStringLiteral(
        "UPDATE trash_operations "
        "SET state = ?, error = ?, updated_at_ms = ?, finished_at_ms = ? "
        "WHERE operation_id = ? AND finished_at_ms IS NULL")))
  {
    return failAndRollback<OperationRecord>(
      database,
      makeSqlError(
        ErrorCode::PrepareFailed,
        QStringLiteral("Failed to prepare operation finish"),
        query.lastError()));
  }

  query.bindValue(0, operationStateName(finalState));
  query.bindValue(1, nonNullText(error));
  query.bindValue(2, now);
  query.bindValue(3, now);
  query.bindValue(4, operationId);
  if (!query.exec())
  {
    return failAndRollback<OperationRecord>(
      database,
      makeSqlError(
        ErrorCode::ExecutionFailed,
        QStringLiteral("Failed to finish trash operation"),
        query.lastError()));
  }
  if (query.numRowsAffected() != 1)
  {
    return failAndRollback<OperationRecord>(
      database,
      makeError(
        ErrorCode::InvalidState, QStringLiteral("Trash operation was finished concurrently")));
  }

  auto committed = commitTransaction(database, QStringLiteral("Failed to commit operation finish"));
  if (!committed) return std::unexpected(committed.error());

  operation->state = finalState;
  operation->updatedAtMs = now;
  operation->finishedAtMs = now;
  operation->error = std::move(error);
  return *operation;
}

TrashJournal::Result<QVector<TrashJournal::ItemRecord>>
  TrashJournal::loadIncompleteItems(QSqlDatabase& database)
{
  auto ready = ensureDatabaseReady(database);
  if (!ready) return std::unexpected(ready.error());

  QSqlQuery query(database);
  query.setForwardOnly(true);
  if (!query.prepare(QStringLiteral(
        "SELECT i.item_id, i.operation_id, i.ordinal, i.state, i.original_path, i.staged_path, "
        "i.path_key, i.volume_serial, i.file_id, i.expected_sha256, i.error, i.created_at_ms, "
        "i.updated_at_ms "
        "FROM trash_items i JOIN trash_operations o ON o.operation_id = i.operation_id "
        "WHERE o.finished_at_ms IS NULL ORDER BY i.operation_id, i.ordinal")))
  {
    return std::unexpected(makeSqlError(
      ErrorCode::PrepareFailed,
      QStringLiteral("Failed to prepare incomplete trash item load"),
      query.lastError()));
  }

  if (!query.exec())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed to load incomplete trash items"),
      query.lastError()));
  }

  QVector<ItemRecord> records;
  while (query.next())
  {
    auto record = itemRecordFromCurrentRow(query);
    if (!record) return std::unexpected(record.error());
    records.append(std::move(*record));
  }

  if (query.lastError().isValid())
  {
    return std::unexpected(makeSqlError(
      ErrorCode::ExecutionFailed,
      QStringLiteral("Failed while reading incomplete trash items"),
      query.lastError()));
  }

  return records;
}

TrashJournal::Result<TrashJournal::ItemUpdate>
  TrashJournal::decideItem(const ReconcileCallback& callback, const ItemRecord& item)
{
  auto decisionResult = [&callback, &item]() -> Result<ReconcileDecision> {
    try
    {
      return callback(item);
    }
    catch (const std::exception& exception)
    {
      return std::unexpected(makeError(
        ErrorCode::CallbackFailed,
        QStringLiteral("Filesystem reconciliation callback threw: %1")
          .arg(QString::fromUtf8(exception.what()))));
    }
    catch (...)
    {
      return std::unexpected(makeError(
        ErrorCode::CallbackFailed,
        QStringLiteral("Filesystem reconciliation callback threw an unknown exception")));
    }
  }();

  ReconcileDecision decision;
  if (!decisionResult)
  {
    if (decisionResult.error().code == ErrorCode::Cancelled)
    {
      return std::unexpected(decisionResult.error());
    }
    decision.state = ItemState::Failed;
    decision.error = callbackFailureText(decisionResult.error());
  }
  else
  {
    decision = std::move(*decisionResult);
  }

  if (
    decision.state != ItemState::Reconciled && decision.state != ItemState::RolledBack
    && decision.state != ItemState::Failed)
  {
    decision.state = ItemState::Failed;
    decision.error =
      QStringLiteral("Filesystem reconciliation callback returned a nonterminal state");
  }
  if (decision.state == ItemState::Failed && decision.error.isEmpty())
  {
    decision.error = QStringLiteral("Filesystem reconciliation callback reported failure");
  }

  ItemUpdate update;
  update.itemId = item.itemId;
  update.stagedPath = std::move(decision.stagedPath);
  update.state = decision.state;
  update.error = std::move(decision.error);
  return update;
}

TrashJournal::Result<TrashJournal::ReconcileReport>
  TrashJournal::reconcileStartup(QSqlDatabase& database, const ReconcileCallback& callback)
{
  if (!callback)
  {
    return std::unexpected(makeError(
      ErrorCode::InvalidArgument,
      QStringLiteral("A filesystem reconciliation callback is required")));
  }

  auto loaded = loadIncompleteItems(database);
  if (!loaded) return std::unexpected(loaded.error());

  ReconcileReport report;
  report.itemsLoaded = loaded->size();

  QVector<qint64> operationOrder;
  QHash<qint64, QVector<ItemRecord>> itemsByOperation;
  for (ItemRecord& item : *loaded)
  {
    if (!itemsByOperation.contains(item.operationId)) operationOrder.append(item.operationId);
    itemsByOperation[item.operationId].append(std::move(item));
  }

  for (const qint64 operationId : operationOrder)
  {
    QVector<ItemRecord>& items = itemsByOperation[operationId];
    for (ItemRecord& item : items)
    {
      if (isCompletedItemState(item.state)) continue;

      ++report.callbacksInvoked;
      auto update = decideItem(callback, item);
      if (!update) return std::unexpected(update.error());
      auto updated = updateItem(database, *update);
      if (!updated) return std::unexpected(updated.error());
      item = std::move(*updated);
    }

    bool anyFailed = false;
    bool allCompleted = true;
    bool allRolledBack = true;
    for (const ItemRecord& item : items)
    {
      anyFailed = anyFailed || item.state == ItemState::Failed;
      allCompleted = allCompleted && isCompletedItemState(item.state);
      allRolledBack = allRolledBack && item.state == ItemState::RolledBack;

      if (item.state == ItemState::Reconciled)
        ++report.reconciled;
      else if (item.state == ItemState::RolledBack)
        ++report.rolledBack;
      else if (item.state == ItemState::Failed)
        ++report.failed;
    }

    if (anyFailed || !allCompleted)
    {
      ++report.operationsRemaining;
      continue;
    }

    const OperationState finalState =
      allRolledBack ? OperationState::RolledBack : OperationState::Reconciled;
    auto finished = finishOperation(database, operationId, finalState);
    if (!finished) return std::unexpected(finished.error());
    ++report.operationsFinished;
  }

  return report;
}
