#include "DatabaseSchema.h"

#include "PathUtils.h"
#include "ScanTypes.h"
#include "DurableScanState.h"

#include <QtCore/QHash>
#include <QtCore/QPair>
#include <QtCore/QStringList>
#include <QtCore/QVector>
#include <QtCore/QtGlobal>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

namespace dedup {

namespace {

constexpr qint64 kMaxStartupIncompleteRunRecoveryRows = 100000;

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
StartupRecoveryTestObserver g_startupRecoveryTestObserver;

void reportStartupRecoveryTestStats(const StartupRecoveryTestStats& stats)
{
  if (g_startupRecoveryTestObserver)
  {
    g_startupRecoveryTestObserver(stats);
  }
}
#endif

void setSqlError(const QSqlQuery& query, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    *errorMessage = query.lastError().text();
  }
}

void setDatabaseError(const QSqlDatabase& db, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    *errorMessage = db.lastError().text();
  }
}

struct ColumnLayout final
{
  QString type;
  bool notNull = false;
  int primaryKeyOrdinal = 0;
};

struct ExpectedColumnLayout final
{
  QString name;
  QString type;
  bool notNull = false;
  int primaryKeyOrdinal = 0;
};

struct SchemaObjectLayout final
{
  QString owner;
  QString sql;
  bool present = false;
};

bool readColumnLayouts(
  QSqlDatabase& db,
  const QString& tableName,
  QHash<QString, ColumnLayout>* columns,
  QString* errorMessage)
{
  if (columns == nullptr)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("A schema column-layout destination is required.");
    }
    return false;
  }
  columns->clear();
  QSqlQuery query(db);
  if (!query.exec(QStringLiteral("PRAGMA table_info(%1)").arg(tableName)))
  {
    setSqlError(query, errorMessage);
    return false;
  }
  while (query.next())
  {
    columns->insert(
      query.value(1).toString(),
      ColumnLayout{
        query.value(2).toString().trimmed().toUpper(),
        query.value(3).toInt() != 0,
        query.value(5).toInt()});
  }
  return true;
}

bool readSchemaObjectLayout(
  QSqlDatabase& db,
  const QString& objectType,
  const QString& objectName,
  SchemaObjectLayout* layout,
  QString* errorMessage)
{
  if (layout == nullptr)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("A schema-object destination is required.");
    }
    return false;
  }
  *layout = {};
  QSqlQuery query(db);
  if (!query.prepare(QStringLiteral(
        "SELECT tbl_name,sql FROM sqlite_schema WHERE type=? AND name=?")))
  {
    setSqlError(query, errorMessage);
    return false;
  }
  query.bindValue(0, objectType);
  query.bindValue(1, objectName);
  if (!query.exec())
  {
    setSqlError(query, errorMessage);
    return false;
  }
  if (!query.next())
  {
    return true;
  }
  layout->present = true;
  layout->owner = query.value(0).toString();
  layout->sql = query.value(1).toString();
  return true;
}

QString normalizePublicationDefinition(
  QString sql,
  const QString& canonicalName,
  const QString& stagingName,
  const QString& canonicalTriggerName = {},
  const QString& stagingTriggerName = {})
{
  sql = sql.toLower().simplified();
  // SQLite omits IF NOT EXISTS from sqlite_schema.sql for index definitions
  // even when it was present in the idempotent CREATE statement.  Treat that
  // clause, and identifier quoting, as syntactic rather than contract
  // differences so the check remains valid after VACUUM/table publication.
  sql.replace(QStringLiteral("if not exists"), QString());
  sql.remove(QLatin1Char('"'));
  sql.remove(QLatin1Char('`'));
  sql.remove(QLatin1Char('['));
  sql.remove(QLatin1Char(']'));
  // Protect object names before normalizing table names: the canonical index
  // token contains `files`, and the staging token contains
  // `scan_publish_files`. Replacing table names first would otherwise corrupt
  // the index/trigger-name comparison.
  const QString canonicalToken = QStringLiteral("__canonical_publication_name__");
  const QString stagingToken = QStringLiteral("__staging_publication_name__");
  if (stagingName.size() > canonicalName.size())
  {
    sql.replace(stagingName.toLower(), stagingToken);
    sql.replace(canonicalName.toLower(), canonicalToken);
  }
  else
  {
    sql.replace(canonicalName.toLower(), canonicalToken);
    sql.replace(stagingName.toLower(), stagingToken);
  }
  if (!canonicalTriggerName.isEmpty())
  {
    sql.replace(canonicalTriggerName.toLower(), QStringLiteral("publication_trigger"));
  }
  if (!stagingTriggerName.isEmpty())
  {
    sql.replace(stagingTriggerName.toLower(), QStringLiteral("__staging_publication_trigger__"));
  }
  // Replace the longer table name first. Otherwise the `files` replacement
  // would leave a different suffix in the staging definition.
  sql.replace(QStringLiteral("scan_publish_files"), QStringLiteral("publication_table"));
  sql.replace(QStringLiteral("files"), QStringLiteral("publication_table"));
  sql.replace(canonicalToken, QStringLiteral("publication_object"));
  sql.replace(stagingToken, QStringLiteral("publication_object"));
  sql.replace(QStringLiteral("__canonical_publication_trigger__"), QStringLiteral("publication_trigger"));
  sql.replace(QStringLiteral("__staging_publication_trigger__"), QStringLiteral("publication_trigger"));
  sql.remove(QLatin1Char(' '));
  // SQLite omits the optional IF NOT EXISTS clause when it stores CREATE
  // INDEX/TRIGGER SQL in sqlite_schema. Treat the declaration and the stored
  // definition as the same contract rather than rejecting every freshly created database.
  sql.remove(QStringLiteral("ifnotexists"));
  return sql;
}

QString normalizeSchemaDefinition(QString sql)
{
  sql = sql.toLower().simplified();
  sql.replace(QStringLiteral("if not exists"), QString());
  sql.remove(QLatin1Char('"'));
  sql.remove(QLatin1Char('`'));
  sql.remove(QLatin1Char('['));
  sql.remove(QLatin1Char(']'));
  return sql.remove(QLatin1Char(' '));
}

const QStringList& canonicalPublicationIndexNames()
{
  static const QStringList names{
    QStringLiteral("idx_files_dir_leaf_unique"),
    QStringLiteral("idx_files_seen"),
    QStringLiteral("idx_files_physical_identity"),
    QStringLiteral("idx_files_invalid_cache_rows"),
    QStringLiteral("idx_files_group_active"),
    QStringLiteral("idx_files_validation_unverified"),
    QStringLiteral("idx_files_validation_verified")};
  return names;
}

const QStringList& scanPublishIndexNames()
{
  static const QStringList names{
    QStringLiteral("idx_scan_publish_dir_leaf_unique"),
    QStringLiteral("idx_scan_publish_seen"),
    QStringLiteral("idx_scan_publish_physical_identity"),
    QStringLiteral("idx_scan_publish_invalid_cache_rows"),
    QStringLiteral("idx_scan_publish_group_active"),
    QStringLiteral("idx_scan_publish_validation_unverified"),
    QStringLiteral("idx_scan_publish_validation_verified")};
  return names;
}

bool executeSchemaIndexStatements(
  QSqlDatabase& db, const QStringList& statements, QString* errorMessage)
{
  for (const QString& statement : statements)
  {
    QSqlQuery query(db);
    if (query.exec(statement))
    {
      continue;
    }
    setSqlError(query, errorMessage);
    return false;
  }
  return true;
}

QStringList canonicalPublicationIndexStatements()
{
  return {
    QStringLiteral(
      "CREATE UNIQUE INDEX IF NOT EXISTS idx_files_dir_leaf_unique "
      "ON files(dir_id, leaf_name)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_files_seen "
      "ON files(last_seen_run, media_type)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_files_physical_identity "
      "ON files(volume_serial, physical_file_id) "
      "WHERE volume_serial <> 0 AND length(physical_file_id) = 16"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_files_invalid_cache_rows "
      "ON files(file_id) "
      "WHERE dir_id <= 0 OR leaf_name = '' "
      "OR size_bytes < 0 OR media_type NOT IN (1, 2) "
      "OR length(hash) <> 32"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_files_group_active "
      "ON files(media_type, hash, size_bytes, width, height) "
      "WHERE typeof(hash) = 'blob' AND length(hash) = 32"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_files_validation_unverified "
      "ON files(volume_serial, last_attempt_ms, first_indexed_ms, file_id) "
      "WHERE last_successful_ms = 0 AND volume_serial <> 0"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_files_validation_verified "
      "ON files(volume_serial, last_successful_ms, first_indexed_ms, file_id) "
      "WHERE last_successful_ms > 0 AND volume_serial <> 0")};
}

QStringList scanPublishIndexStatements()
{
  return {
    QStringLiteral(
      "CREATE UNIQUE INDEX IF NOT EXISTS idx_scan_publish_dir_leaf_unique "
      "ON scan_publish_files(dir_id, leaf_name)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_publish_seen "
      "ON scan_publish_files(last_seen_run, media_type)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_publish_physical_identity "
      "ON scan_publish_files(volume_serial, physical_file_id) "
      "WHERE volume_serial <> 0 AND length(physical_file_id) = 16"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_publish_invalid_cache_rows "
      "ON scan_publish_files(file_id) "
      "WHERE dir_id <= 0 OR leaf_name = '' "
      "OR size_bytes < 0 OR media_type NOT IN (1, 2) "
      "OR length(hash) <> 32"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_publish_group_active "
      "ON scan_publish_files(media_type, hash, size_bytes, width, height) "
      "WHERE typeof(hash) = 'blob' AND length(hash) = 32"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_publish_validation_unverified "
      "ON scan_publish_files(volume_serial, last_attempt_ms, first_indexed_ms, file_id) "
      "WHERE last_successful_ms = 0 AND volume_serial <> 0"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_publish_validation_verified "
      "ON scan_publish_files(volume_serial, last_successful_ms, first_indexed_ms, file_id) "
      "WHERE last_successful_ms > 0 AND volume_serial <> 0")};
}

bool publicationIndexOwner(
  const QSqlDatabase& db,
  const QString& indexName,
  QString* owner,
  bool* present,
  QString* errorMessage)
{
  if (owner != nullptr)
  {
    owner->clear();
  }
  if (present != nullptr)
  {
    *present = false;
  }
  QSqlQuery query(db);
  if (!query.prepare(
        QStringLiteral("SELECT tbl_name FROM sqlite_schema WHERE type='index' AND name=?")))
  {
    setSqlError(query, errorMessage);
    return false;
  }
  query.bindValue(0, indexName);
  if (!query.exec())
  {
    setSqlError(query, errorMessage);
    return false;
  }
  if (!query.next())
  {
    return true;
  }
  if (present != nullptr)
  {
    *present = true;
  }
  if (owner != nullptr)
  {
    *owner = query.value(0).toString();
  }
  return true;
}

struct ForeignKeyConstraintLayout final
{
  QString tableName;
  QStringList fromColumns;
  QStringList referencedColumns;
  QString referencedTable;
  QString onUpdate;
  QString onDelete;
  QString match;

  bool operator==(const ForeignKeyConstraintLayout&) const = default;

  [[nodiscard]] QString canonicalKey() const
  {
    return QStringList{
             tableName,
             fromColumns.join(QLatin1Char(',')),
             referencedTable,
             referencedColumns.join(QLatin1Char(',')),
             onUpdate,
             onDelete,
             match}
      .join(QChar(0x1f));
  }
};

bool readForeignKeyConstraintLayouts(
  QSqlDatabase& db,
  const QString& tableName,
  QVector<ForeignKeyConstraintLayout>* constraints,
  QString* errorMessage)
{
  if (constraints == nullptr)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("A foreign-key layout destination is required.");
    }
    return false;
  }
  constraints->clear();
  QHash<int, qsizetype> positions;
  QSqlQuery query(db);
  if (!query.exec(QStringLiteral("PRAGMA foreign_key_list(%1)").arg(tableName)))
  {
    setSqlError(query, errorMessage);
    return false;
  }
  while (query.next())
  {
    const int id = query.value(0).toInt();
    const int sequence = query.value(1).toInt();
    qsizetype position = positions.value(id, -1);
    if (position < 0)
    {
      position = constraints->size();
      positions.insert(id, position);
      constraints->push_back(ForeignKeyConstraintLayout{
        tableName,
        {},
        {},
        query.value(2).toString().trimmed().toLower(),
        query.value(5).toString().trimmed().toUpper(),
        query.value(6).toString().trimmed().toUpper(),
        query.value(7).toString().trimmed().toUpper()});
    }
    if (sequence < 0)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
          "SQLite returned an invalid foreign-key column sequence for table '%1'.")
                          .arg(tableName);
      }
      return false;
    }
    ForeignKeyConstraintLayout& constraint = (*constraints)[position];
    if (constraint.fromColumns.size() <= sequence)
    {
      constraint.fromColumns.resize(sequence + 1);
      constraint.referencedColumns.resize(sequence + 1);
    }
    constraint.fromColumns[sequence] = query.value(3).toString().trimmed().toLower();
    constraint.referencedColumns[sequence] = query.value(4).toString().trimmed().toLower();
  }
  return true;
}

bool foreignKeyLayoutIsValid(
  QSqlDatabase& db,
  const bool v1MembershipLayout,
  const bool v1SpoolLayout,
  bool* valid,
  QString* errorMessage)
{
  if (valid != nullptr)
  {
    *valid = false;
  }

  QVector<ForeignKeyConstraintLayout> expected{
    {QStringLiteral("scan_volume_journals"),
     {QStringLiteral("completed_run")},
     {QStringLiteral("id")},
     QStringLiteral("scan_runs"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_stage_files"),
     {QStringLiteral("last_seen_run")},
     {QStringLiteral("id")},
     QStringLiteral("scan_runs"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_gc_cursor"),
     {QStringLiteral("session_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_candidate_membership"),
     {QStringLiteral("session_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_scopes"),
     {QStringLiteral("session_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_volumes"),
     {QStringLiteral("session_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_volume_deferrals"),
     {QStringLiteral("session_id"), QStringLiteral("volume_key")},
     {QStringLiteral("session_id"), QStringLiteral("volume_key")},
     QStringLiteral("scan_discovery_volumes"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_volume_admission"),
     {QStringLiteral("session_id"), QStringLiteral("volume_key")},
     {QStringLiteral("session_id"), QStringLiteral("volume_key")},
     QStringLiteral("scan_discovery_volumes"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_journal_materialization_witness"),
     {QStringLiteral("session_id"), QStringLiteral("volume_key")},
     {QStringLiteral("session_id"), QStringLiteral("volume_key")},
     QStringLiteral("scan_discovery_volumes"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_journal_materialization_dispositions"),
     {QStringLiteral("session_id"), QStringLiteral("volume_key")},
     {QStringLiteral("session_id"), QStringLiteral("volume_key")},
     QStringLiteral("scan_discovery_journal_materialization_witness"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_journal_candidates"),
     {QStringLiteral("session_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_dirs"),
     {QStringLiteral("session_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_dirs"),
     {QStringLiteral("parent_directory_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_dirs"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_directory_completion_queue"),
     {QStringLiteral("session_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_directory_completion_queue"),
     {QStringLiteral("directory_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_dirs"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_files"),
     {QStringLiteral("session_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_files"),
     {QStringLiteral("directory_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_dirs"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_discovery_file_spool"),
     {QStringLiteral("session_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("scan_change_queue"),
     {QStringLiteral("session_id")},
     {QStringLiteral("id")},
     QStringLiteral("scan_discovery_sessions"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")},
    {QStringLiteral("cache_validation_run_scopes"),
     {QStringLiteral("run_id")},
     {QStringLiteral("id")},
     QStringLiteral("cache_validation_runs"),
     QStringLiteral("NO ACTION"),
     QStringLiteral("CASCADE"),
     QStringLiteral("NONE")}};

  if (!v1MembershipLayout)
  {
    expected.push_back(
      {QStringLiteral("scan_discovery_membership_prefixes"),
       {QStringLiteral("session_id")},
       {QStringLiteral("id")},
       QStringLiteral("scan_discovery_sessions"),
       QStringLiteral("NO ACTION"),
       QStringLiteral("CASCADE"),
       QStringLiteral("NONE")});
    expected.push_back(
      {QStringLiteral("scan_discovery_candidate_membership"),
       {QStringLiteral("session_id"), QStringLiteral("prefix_id")},
       {QStringLiteral("session_id"), QStringLiteral("id")},
       QStringLiteral("scan_discovery_membership_prefixes"),
       QStringLiteral("NO ACTION"),
       QStringLiteral("CASCADE"),
       QStringLiteral("NONE")});
  }
  if (v1SpoolLayout)
  {
    expected.push_back(
      {QStringLiteral("scan_discovery_file_spool"),
       {QStringLiteral("directory_id")},
       {QStringLiteral("id")},
       QStringLiteral("scan_discovery_dirs"),
       QStringLiteral("NO ACTION"),
       QStringLiteral("CASCADE"),
       QStringLiteral("NONE")});
  }
  else
  {
    expected.push_back(
      {QStringLiteral("scan_discovery_file_spool"),
       {QStringLiteral("session_id"), QStringLiteral("directory_id")},
       {QStringLiteral("session_id"), QStringLiteral("id")},
       QStringLiteral("scan_discovery_dirs"),
       QStringLiteral("NO ACTION"),
       QStringLiteral("CASCADE"),
       QStringLiteral("NONE")});
  }

  QStringList tables{
    QStringLiteral("scan_volume_journals"),
    QStringLiteral("scan_stage_files"),
    QStringLiteral("scan_discovery_gc_cursor"),
    QStringLiteral("scan_discovery_candidate_membership"),
    QStringLiteral("scan_discovery_scopes"),
    QStringLiteral("scan_discovery_volumes"),
    QStringLiteral("scan_discovery_volume_deferrals"),
    QStringLiteral("scan_discovery_volume_admission"),
    QStringLiteral("scan_discovery_journal_materialization_witness"),
    QStringLiteral("scan_discovery_journal_materialization_dispositions"),
    QStringLiteral("scan_discovery_journal_candidates"),
    QStringLiteral("scan_journal_stage_run_markers"),
    QStringLiteral("scan_prepared_stage_run_markers"),
    QStringLiteral("scan_discovery_dirs"),
    QStringLiteral("scan_directory_completion_queue"),
    QStringLiteral("scan_discovery_files"),
    QStringLiteral("scan_discovery_file_spool"),
    QStringLiteral("scan_change_queue"),
    QStringLiteral("cache_validation_run_scopes")};
  if (!v1MembershipLayout)
  {
    tables.push_back(QStringLiteral("scan_discovery_membership_prefixes"));
  }

  bool layoutValid = true;
  for (const QString& table : tables)
  {
    QVector<ForeignKeyConstraintLayout> expectedForTable;
    for (const ForeignKeyConstraintLayout& constraint : expected)
    {
      if (constraint.tableName == table)
      {
        expectedForTable.push_back(constraint);
      }
    }

    QVector<ForeignKeyConstraintLayout> observed;
    if (!readForeignKeyConstraintLayouts(db, table, &observed, errorMessage))
    {
      return false;
    }
    std::sort(
      expectedForTable.begin(), expectedForTable.end(), [](const auto& left, const auto& right) {
        return left.canonicalKey() < right.canonicalKey();
      });
    std::sort(observed.begin(), observed.end(), [](const auto& left, const auto& right) {
      return left.canonicalKey() < right.canonicalKey();
    });
    if (observed != expectedForTable)
    {
      layoutValid = false;
    }
  }
  if (valid != nullptr)
  {
    *valid = layoutValid;
  }
  return true;
}

bool currentForeignKeyLayoutIsValid(QSqlDatabase& db, bool* valid, QString* errorMessage)
{
  return foreignKeyLayoutIsValid(db, false, false, valid, errorMessage);
}

bool currentStorageLayoutIsValid(QSqlDatabase& db, bool* valid, QString* errorMessage)
{
  if (valid != nullptr)
  {
    *valid = false;
  }
  const auto columnsMatchExactly = [](const QHash<QString, ColumnLayout>& columns,
                                      const QVector<ExpectedColumnLayout>& expected) {
    if (columns.size() != expected.size())
    {
      return false;
    }
    for (const ExpectedColumnLayout& column : expected)
    {
      const auto found = columns.constFind(column.name);
      if (
        found == columns.cend() || found->type != column.type
        || found->notNull != column.notNull
        || found->primaryKeyOrdinal != column.primaryKeyOrdinal)
      {
        return false;
      }
    }
    return true;
  };

  const QVector<ExpectedColumnLayout> fileDirectoryColumns{
    {QStringLiteral("dir_id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("dir_path"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("dir_key"), QStringLiteral("BLOB"), true, 0}};
  const QVector<ExpectedColumnLayout> canonicalColumns{
    {QStringLiteral("file_id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("dir_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("leaf_name"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("hash"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("size_bytes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("media_type"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("width"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("height"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("modified_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("accessed_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("volume_serial"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("physical_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("change_time_100ns"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("link_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("reparse_tag"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("attributes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_seen_run"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("discovery_session_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("first_indexed_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_attempt_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_successful_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_manual_run_id"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> stageColumns{
    {QStringLiteral("dir_id"), QStringLiteral("INTEGER"), true, 2},
    {QStringLiteral("leaf_name"), QStringLiteral("TEXT"), true, 3},
    {QStringLiteral("hash"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("size_bytes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("media_type"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("width"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("height"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("modified_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("accessed_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("volume_serial"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("physical_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("change_time_100ns"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("link_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("reparse_tag"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("attributes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_seen_run"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("skip_reason"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("cloud_verified"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("discovery_session_id"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> gcCursorColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("phase"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("table_name"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("cursor_kind"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_numeric_key"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_blob_key"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("updated_ms"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> membershipPrefixColumns{
    {QStringLiteral("id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("dir_key"), QStringLiteral("TEXT"), true, 0}};
  const QVector<ExpectedColumnLayout> candidateMembershipColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("prefix_id"), QStringLiteral("INTEGER"), true, 2},
    {QStringLiteral("leaf_hash"), QStringLiteral("BLOB"), true, 3},
    {QStringLiteral("plan_generation"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("checked_generation"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> completionQueueColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("directory_id"), QStringLiteral("INTEGER"), true, 2},
    {QStringLiteral("queued_ms"), QStringLiteral("INTEGER"), true, 0}};
  // Discovery tables are written by every scan; a mismatch here would make
  // each scan fail with an SQL error instead of offering the clean reset.
  const QVector<ExpectedColumnLayout> discoveryDirectoryColumns{
    {QStringLiteral("id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("scope_ordinal"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("generation"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("relative_path"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("relative_path_key"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("volume_key"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("directory_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("parent_directory_id"), QStringLiteral("INTEGER"), false, 0},
    {QStringLiteral("state"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("lease_token"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("pending_file_jobs"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("retry_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("error"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("traversal_retry_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("cloud_backed"), QStringLiteral("INTEGER"), true, 0}};
  // The admitted file queue retains an autoincrement id and per-file work
  // state, whereas its overflow spool clusters directly on its composite
  // primary key without a separate rowid B-tree.
  const QVector<ExpectedColumnLayout> discoverySpoolColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("directory_id"), QStringLiteral("INTEGER"), true, 2},
    {QStringLiteral("entry_kind"), QStringLiteral("INTEGER"), true, 3},
    {QStringLiteral("entry_key"), QStringLiteral("BLOB"), true, 4},
    {QStringLiteral("relative_path"), QStringLiteral("TEXT"), false, 0},
    {QStringLiteral("leaf_name"), QStringLiteral("TEXT"), false, 0},
    {QStringLiteral("volume_serial"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("parent_volume_serial"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("parent_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("media_type"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("size_bytes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_modified_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_accessed_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("attributes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("reparse_tag"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("updated_ms"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> discoveryFileColumns{
    {QStringLiteral("id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("directory_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("relative_path"), QStringLiteral("TEXT"), false, 0},
    {QStringLiteral("path_key"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("leaf_name"), QStringLiteral("TEXT"), false, 0},
    {QStringLiteral("leaf_key"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("volume_serial"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("parent_volume_serial"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("parent_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("media_type"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("size_bytes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_modified_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_accessed_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("attributes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("reparse_tag"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("updated_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("state"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("retry_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("error"), QStringLiteral("TEXT"), true, 0}};
  const QVector<ExpectedColumnLayout> cloudWorkColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("work_kind"), QStringLiteral("INTEGER"), true, 2},
    {QStringLiteral("work_id"), QStringLiteral("INTEGER"), true, 3},
    {QStringLiteral("file_id"), QStringLiteral("INTEGER"), false, 0},
    {QStringLiteral("directory_id"), QStringLiteral("INTEGER"), false, 0},
    {QStringLiteral("scope_ordinal"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("directory_path_key"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("file_path_key"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("file_leaf_key"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("generation"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("physical_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("lease_token"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("attempt_token"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("retry_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("next_retry_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("rediscovery_required"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("reason"), QStringLiteral("TEXT"), true, 0}};

  QHash<QString, ColumnLayout> fileDirectories;
  QHash<QString, ColumnLayout> files;
  QHash<QString, ColumnLayout> publish;
  QHash<QString, ColumnLayout> stage;
  QHash<QString, ColumnLayout> gcCursor;
  QHash<QString, ColumnLayout> membershipPrefixes;
  QHash<QString, ColumnLayout> candidateMembership;
  QHash<QString, ColumnLayout> completionQueue;
  QHash<QString, ColumnLayout> discoveryDirectories;
  QHash<QString, ColumnLayout> discoveryFiles;
  QHash<QString, ColumnLayout> discoverySpool;
  QHash<QString, ColumnLayout> cloudWork;
  if (
    !readColumnLayouts(db, QStringLiteral("file_directories"), &fileDirectories, errorMessage)
    || !readColumnLayouts(db, QStringLiteral("files"), &files, errorMessage)
    || !readColumnLayouts(db, QStringLiteral("scan_publish_files"), &publish, errorMessage)
    || !readColumnLayouts(db, QStringLiteral("scan_stage_files"), &stage, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_gc_cursor"), &gcCursor, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_membership_prefixes"), &membershipPrefixes, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_candidate_membership"), &candidateMembership, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_directory_completion_queue"), &completionQueue, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_dirs"), &discoveryDirectories, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_files"), &discoveryFiles, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_file_spool"), &discoverySpool, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_cloud_work"), &cloudWork, errorMessage))
  {
    return false;
  }

  SchemaObjectLayout fileDirectoriesIndex;
  SchemaObjectLayout legacyValidationStateTable;
  if (
    !readSchemaObjectLayout(
      db, QStringLiteral("index"), QStringLiteral("idx_file_directories_dir_key"),
      &fileDirectoriesIndex, errorMessage)
    || !readSchemaObjectLayout(
      db, QStringLiteral("table"), QStringLiteral("cache_validation_file_state"),
      &legacyValidationStateTable, errorMessage))
  {
    return false;
  }

  const bool layoutValid =
    columnsMatchExactly(fileDirectories, fileDirectoryColumns)
    && fileDirectoriesIndex.present
    && fileDirectoriesIndex.owner == QStringLiteral("file_directories")
    && normalizeSchemaDefinition(fileDirectoriesIndex.sql)
         == normalizeSchemaDefinition(QStringLiteral(
           "CREATE UNIQUE INDEX idx_file_directories_dir_key ON file_directories(dir_key)"))
    && !legacyValidationStateTable.present
    && columnsMatchExactly(files, canonicalColumns) && columnsMatchExactly(publish, canonicalColumns)
    && columnsMatchExactly(stage, stageColumns)
    && columnsMatchExactly(gcCursor, gcCursorColumns)
    && columnsMatchExactly(membershipPrefixes, membershipPrefixColumns)
    && columnsMatchExactly(candidateMembership, candidateMembershipColumns)
    && columnsMatchExactly(completionQueue, completionQueueColumns)
    && columnsMatchExactly(discoveryDirectories, discoveryDirectoryColumns)
    && columnsMatchExactly(discoveryFiles, discoveryFileColumns)
    && columnsMatchExactly(discoverySpool, discoverySpoolColumns)
    && columnsMatchExactly(cloudWork, cloudWorkColumns);
  bool foreignKeysValid = false;
  if (!currentForeignKeyLayoutIsValid(db, &foreignKeysValid, errorMessage))
  {
    return false;
  }
  bool publicationIndexesValid = true;
  const QStringList& canonicalIndexes = canonicalPublicationIndexNames();
  const QStringList& stagingIndexes = scanPublishIndexNames();
  const QStringList canonicalIndexDefinitions = canonicalPublicationIndexStatements();
  const QStringList stagingIndexDefinitions = scanPublishIndexStatements();
  const auto expectedIndexDefinition = [](
                             const QString& indexName, const QStringList& definitions) {
    for (const QString& definition : definitions)
    {
      if (definition.contains(indexName, Qt::CaseInsensitive))
      {
        return definition;
      }
    }
    return QString{};
  };
  if (canonicalIndexes.size() != stagingIndexes.size())
  {
    publicationIndexesValid = false;
  }
  else
  {
    for (qsizetype index = 0; index < canonicalIndexes.size(); ++index)
    {
      QString canonicalOwner;
      QString stagingOwner;
      bool canonicalPresent = false;
      bool stagingPresent = false;
      if (
        !publicationIndexOwner(
          db,
          canonicalIndexes.at(index),
          &canonicalOwner,
          &canonicalPresent,
          errorMessage)
        || !publicationIndexOwner(
          db,
          stagingIndexes.at(index),
          &stagingOwner,
          &stagingPresent,
          errorMessage))
      {
        return false;
      }
      const bool canonicalOnFiles = canonicalPresent && canonicalOwner == QStringLiteral("files");
      const bool canonicalOnStaging =
        canonicalPresent && canonicalOwner == QStringLiteral("scan_publish_files");
      const bool stagingOnFiles = stagingPresent && stagingOwner == QStringLiteral("files");
      const bool stagingOnStaging =
        stagingPresent && stagingOwner == QStringLiteral("scan_publish_files");
      if (!((canonicalOnFiles && stagingOnStaging) || (canonicalOnStaging && stagingOnFiles)))
      {
        publicationIndexesValid = false;
      }

      SchemaObjectLayout canonicalDefinition;
      SchemaObjectLayout stagingDefinition;
      const QString expectedCanonicalDefinition =
        expectedIndexDefinition(canonicalIndexes.at(index), canonicalIndexDefinitions);
      const QString expectedStagingDefinition =
        expectedIndexDefinition(stagingIndexes.at(index), stagingIndexDefinitions);
      if (
        !readSchemaObjectLayout(
          db, QStringLiteral("index"), canonicalIndexes.at(index), &canonicalDefinition,
          errorMessage)
        || !readSchemaObjectLayout(
          db, QStringLiteral("index"), stagingIndexes.at(index), &stagingDefinition,
          errorMessage))
      {
        return false;
      }
      if (
        !canonicalDefinition.present || !stagingDefinition.present
        || canonicalDefinition.sql.isEmpty() || stagingDefinition.sql.isEmpty()
        || expectedCanonicalDefinition.isEmpty() || expectedStagingDefinition.isEmpty()
        || normalizePublicationDefinition(
             canonicalDefinition.sql, canonicalIndexes.at(index), stagingIndexes.at(index))
             != normalizePublicationDefinition(
               stagingDefinition.sql, canonicalIndexes.at(index), stagingIndexes.at(index))
        || normalizePublicationDefinition(
             canonicalDefinition.sql, canonicalIndexes.at(index), stagingIndexes.at(index))
             != normalizePublicationDefinition(
               expectedCanonicalDefinition, canonicalIndexes.at(index), stagingIndexes.at(index))
        || normalizePublicationDefinition(
             stagingDefinition.sql, canonicalIndexes.at(index), stagingIndexes.at(index))
             != normalizePublicationDefinition(
               expectedStagingDefinition, canonicalIndexes.at(index), stagingIndexes.at(index)))
      {
        publicationIndexesValid = false;
      }
    }
  }

  // The completion queue guards are not swapped, but they are part of the
  // frontier contract: GC must reject a directory id from another session.
  // Compare their complete definitions rather than only looking for the
  // diagnostic text: a trigger that raises the same message unconditionally
  // (or on the wrong operation) would otherwise pass this gate.
  {
    const QVector<QPair<QString, QString>> completionTriggerDefinitions{
      {QStringLiteral("trg_scan_completion_queue_session_insert"),
       QStringLiteral(
         "CREATE TRIGGER IF NOT EXISTS trg_scan_completion_queue_session_insert "
         "BEFORE INSERT ON scan_directory_completion_queue "
         "WHEN NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS directory "
         "WHERE directory.id=NEW.directory_id AND directory.session_id=NEW.session_id) "
         "BEGIN SELECT RAISE(ABORT,'completion queue session mismatch'); END")},
      {QStringLiteral("trg_scan_completion_queue_session_update"),
       QStringLiteral(
         "CREATE TRIGGER IF NOT EXISTS trg_scan_completion_queue_session_update "
         "BEFORE UPDATE OF session_id,directory_id ON scan_directory_completion_queue "
         "WHEN NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS directory "
         "WHERE directory.id=NEW.directory_id AND directory.session_id=NEW.session_id) "
         "BEGIN SELECT RAISE(ABORT,'completion queue session mismatch'); END")}};
    for (const auto& triggerDefinition : completionTriggerDefinitions)
    {
      SchemaObjectLayout completionTrigger;
      if (!readSchemaObjectLayout(
            db, QStringLiteral("trigger"), triggerDefinition.first, &completionTrigger,
            errorMessage))
      {
        return false;
      }
      if (
        !completionTrigger.present
        || completionTrigger.owner != QStringLiteral("scan_directory_completion_queue")
        || normalizeSchemaDefinition(completionTrigger.sql)
             != normalizeSchemaDefinition(triggerDefinition.second))
      {
        publicationIndexesValid = false;
      }
    }
  }
  if (valid != nullptr)
  {
    *valid = layoutValid && foreignKeysValid && publicationIndexesValid;
  }
  return true;
}

int readDatabaseSchemaVersion(QSqlDatabase& db, QString* errorMessage)
{
  QSqlQuery query(db);
  if (!query.exec(QStringLiteral("PRAGMA user_version")))
  {
    setSqlError(query, errorMessage);
    return -1;
  }
  if (!query.next())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Failed to read SQLite user_version.");
    }
    return -1;
  }
  return qMax(0, query.value(0).toInt());
}

bool writeDatabaseSchemaVersion(QSqlDatabase& db, int version, QString* errorMessage)
{
  QSqlQuery query(db);
  if (!query.exec(QStringLiteral("PRAGMA user_version = %1").arg(version)))
  {
    setSqlError(query, errorMessage);
    return false;
  }
  return true;
}

struct V1StorageLayoutInspection final
{
  bool valid = false;
  bool needsMembershipMigration = false;
  bool needsSpoolMigration = false;
};

bool inspectV1StorageLayout(
  QSqlDatabase& db, V1StorageLayoutInspection* inspection, QString* errorMessage)
{
  if (inspection == nullptr)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("A v1 layout inspection destination is required.");
    }
    return false;
  }
  *inspection = {};

  SchemaObjectLayout fileDirectoriesTable;
  SchemaObjectLayout scanRunsTable;
  SchemaObjectLayout membershipPrefixesTable;
  if (
    !readSchemaObjectLayout(
      db, QStringLiteral("table"), QStringLiteral("file_directories"), &fileDirectoriesTable,
      errorMessage)
    || !readSchemaObjectLayout(
      db, QStringLiteral("table"), QStringLiteral("scan_runs"), &scanRunsTable, errorMessage)
    || !readSchemaObjectLayout(
      db, QStringLiteral("table"), QStringLiteral("scan_discovery_membership_prefixes"),
      &membershipPrefixesTable, errorMessage))
  {
    return false;
  }
  if (fileDirectoriesTable.present || !scanRunsTable.present)
  {
    return true;
  }

  const auto columnsMatchExactly = [](const QHash<QString, ColumnLayout>& columns,
                                      const QVector<ExpectedColumnLayout>& expected) {
    if (columns.size() != expected.size())
    {
      return false;
    }
    for (const ExpectedColumnLayout& column : expected)
    {
      const auto found = columns.constFind(column.name);
      if (
        found == columns.cend() || found->type != column.type
        || found->notNull != column.notNull
        || found->primaryKeyOrdinal != column.primaryKeyOrdinal)
      {
        return false;
      }
    }
    return true;
  };

  const QVector<ExpectedColumnLayout> v1CanonicalColumns{
    {QStringLiteral("file_id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("path"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("path_key"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("hash"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("size_bytes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("media_type"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("width"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("height"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("modified_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("accessed_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("oldest_touch_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("newest_touch_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("volume_serial"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("physical_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("change_time_100ns"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("link_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("reparse_tag"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("attributes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_seen_run"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("discovery_session_id"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> v1StageColumns{
    {QStringLiteral("path"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("path_key"), QStringLiteral("BLOB"), true, 2},
    {QStringLiteral("hash"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("size_bytes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("media_type"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("width"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("height"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("modified_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("accessed_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("oldest_touch_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("newest_touch_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("volume_serial"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("physical_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("change_time_100ns"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("link_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("reparse_tag"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("attributes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_seen_run"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("skip_reason"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("cloud_verified"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("discovery_session_id"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> v1ValidationColumns{
    {QStringLiteral("file_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("volume_serial"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("first_indexed_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_attempt_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_successful_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_manual_run_id"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> gcCursorColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("phase"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("table_name"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("cursor_kind"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_numeric_key"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("last_blob_key"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("updated_ms"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> v1MembershipColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("path_key"), QStringLiteral("BLOB"), true, 2},
    {QStringLiteral("first_seen_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("plan_generation"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("checked_generation"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> v2MembershipPrefixColumns{
    {QStringLiteral("id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("dir_key"), QStringLiteral("TEXT"), true, 0}};
  const QVector<ExpectedColumnLayout> v2MembershipColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("prefix_id"), QStringLiteral("INTEGER"), true, 2},
    {QStringLiteral("leaf_hash"), QStringLiteral("BLOB"), true, 3},
    {QStringLiteral("plan_generation"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("checked_generation"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> completionQueueColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("directory_id"), QStringLiteral("INTEGER"), true, 2},
    {QStringLiteral("queued_ms"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> discoveryDirectoryColumns{
    {QStringLiteral("id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("scope_ordinal"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("generation"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("relative_path"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("relative_path_key"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("volume_key"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("directory_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("parent_directory_id"), QStringLiteral("INTEGER"), false, 0},
    {QStringLiteral("state"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("lease_token"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("pending_file_jobs"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("retry_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("error"), QStringLiteral("TEXT"), true, 0},
    {QStringLiteral("traversal_retry_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("cloud_backed"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> v1SpoolColumns{
    {QStringLiteral("id"), QStringLiteral("INTEGER"), false, 1},
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("directory_id"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("relative_path"), QStringLiteral("TEXT"), false, 0},
    {QStringLiteral("path_key"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("leaf_name"), QStringLiteral("TEXT"), false, 0},
    {QStringLiteral("leaf_key"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("volume_serial"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("parent_volume_serial"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("parent_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("media_type"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("size_bytes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_modified_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_accessed_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("attributes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("reparse_tag"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("updated_ms"), QStringLiteral("INTEGER"), true, 0}};
  const QVector<ExpectedColumnLayout> v2SpoolColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("directory_id"), QStringLiteral("INTEGER"), true, 2},
    {QStringLiteral("entry_kind"), QStringLiteral("INTEGER"), true, 3},
    {QStringLiteral("entry_key"), QStringLiteral("BLOB"), true, 4},
    {QStringLiteral("relative_path"), QStringLiteral("TEXT"), false, 0},
    {QStringLiteral("leaf_name"), QStringLiteral("TEXT"), false, 0},
    {QStringLiteral("volume_serial"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("parent_volume_serial"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("parent_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("media_type"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("size_bytes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_modified_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("file_accessed_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("attributes"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("reparse_tag"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("created_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("updated_ms"), QStringLiteral("INTEGER"), true, 0}};
  QVector<ExpectedColumnLayout> discoveryFileColumns = v1SpoolColumns;
  discoveryFileColumns.append(
    {{QStringLiteral("state"), QStringLiteral("INTEGER"), true, 0},
     {QStringLiteral("retry_count"), QStringLiteral("INTEGER"), true, 0},
     {QStringLiteral("error"), QStringLiteral("TEXT"), true, 0}});
  const QVector<ExpectedColumnLayout> cloudWorkColumns{
    {QStringLiteral("session_id"), QStringLiteral("INTEGER"), true, 1},
    {QStringLiteral("work_kind"), QStringLiteral("INTEGER"), true, 2},
    {QStringLiteral("work_id"), QStringLiteral("INTEGER"), true, 3},
    {QStringLiteral("file_id"), QStringLiteral("INTEGER"), false, 0},
    {QStringLiteral("directory_id"), QStringLiteral("INTEGER"), false, 0},
    {QStringLiteral("scope_ordinal"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("directory_path_key"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("file_path_key"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("file_leaf_key"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("generation"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("physical_file_id"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("lease_token"), QStringLiteral("BLOB"), false, 0},
    {QStringLiteral("attempt_token"), QStringLiteral("BLOB"), true, 0},
    {QStringLiteral("retry_count"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("next_retry_ms"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("rediscovery_required"), QStringLiteral("INTEGER"), true, 0},
    {QStringLiteral("reason"), QStringLiteral("TEXT"), true, 0}};

  QHash<QString, ColumnLayout> files;
  QHash<QString, ColumnLayout> publish;
  QHash<QString, ColumnLayout> stage;
  QHash<QString, ColumnLayout> validation;
  QHash<QString, ColumnLayout> gcCursor;
  QHash<QString, ColumnLayout> membershipPrefixes;
  QHash<QString, ColumnLayout> candidateMembership;
  QHash<QString, ColumnLayout> completionQueue;
  QHash<QString, ColumnLayout> discoveryDirectories;
  QHash<QString, ColumnLayout> discoveryFiles;
  QHash<QString, ColumnLayout> discoverySpool;
  QHash<QString, ColumnLayout> cloudWork;
  if (
    !readColumnLayouts(db, QStringLiteral("files"), &files, errorMessage)
    || !readColumnLayouts(db, QStringLiteral("scan_publish_files"), &publish, errorMessage)
    || !readColumnLayouts(db, QStringLiteral("scan_stage_files"), &stage, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("cache_validation_file_state"), &validation, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_gc_cursor"), &gcCursor, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_candidate_membership"), &candidateMembership, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_directory_completion_queue"), &completionQueue, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_dirs"), &discoveryDirectories, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_files"), &discoveryFiles, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_file_spool"), &discoverySpool, errorMessage)
    || !readColumnLayouts(
      db, QStringLiteral("scan_discovery_cloud_work"), &cloudWork, errorMessage))
  {
    return false;
  }
  if (
    membershipPrefixesTable.present
    && !readColumnLayouts(
      db, QStringLiteral("scan_discovery_membership_prefixes"), &membershipPrefixes, errorMessage))
  {
    return false;
  }

  bool membershipLayoutValid = false;
  if (!membershipPrefixesTable.present)
  {
    membershipLayoutValid = columnsMatchExactly(candidateMembership, v1MembershipColumns);
    inspection->needsMembershipMigration = membershipLayoutValid;
  }
  else
  {
    membershipLayoutValid =
      columnsMatchExactly(membershipPrefixes, v2MembershipPrefixColumns)
      && columnsMatchExactly(candidateMembership, v2MembershipColumns);
    inspection->needsMembershipMigration = false;
  }

  bool spoolLayoutValid = false;
  if (columnsMatchExactly(discoverySpool, v1SpoolColumns))
  {
    spoolLayoutValid = true;
    inspection->needsSpoolMigration = true;
  }
  else if (columnsMatchExactly(discoverySpool, v2SpoolColumns))
  {
    spoolLayoutValid = true;
    inspection->needsSpoolMigration = false;
  }

  const bool columnsValid =
    columnsMatchExactly(files, v1CanonicalColumns)
    && columnsMatchExactly(publish, v1CanonicalColumns)
    && columnsMatchExactly(stage, v1StageColumns)
    && columnsMatchExactly(validation, v1ValidationColumns)
    && columnsMatchExactly(gcCursor, gcCursorColumns) && membershipLayoutValid && spoolLayoutValid
    && columnsMatchExactly(completionQueue, completionQueueColumns)
    && columnsMatchExactly(discoveryDirectories, discoveryDirectoryColumns)
    && columnsMatchExactly(discoveryFiles, discoveryFileColumns)
    && columnsMatchExactly(cloudWork, cloudWorkColumns);
  if (!columnsValid)
  {
    return true;
  }

  bool foreignKeysValid = false;
  if (!foreignKeyLayoutIsValid(
        db,
        inspection->needsMembershipMigration,
        inspection->needsSpoolMigration,
        &foreignKeysValid,
        errorMessage))
  {
    return false;
  }
  if (!foreignKeysValid)
  {
    return true;
  }

  struct V1IndexContract final
  {
    QString canonicalName;
    QString stagingName;
    QString expectedCanonicalSql;
    QString expectedStagingSql;
  };
  const QVector<V1IndexContract> v1IndexContracts{
    {QStringLiteral("idx_files_path_key_unique"),
     QStringLiteral("idx_scan_publish_path_key_unique"),
     QStringLiteral("CREATE UNIQUE INDEX IF NOT EXISTS idx_files_path_key_unique ON files(path_key)"),
     QStringLiteral(
       "CREATE UNIQUE INDEX IF NOT EXISTS idx_scan_publish_path_key_unique "
       "ON scan_publish_files(path_key)")},
    {QStringLiteral("idx_files_seen"),
     QStringLiteral("idx_scan_publish_seen"),
     QStringLiteral("CREATE INDEX IF NOT EXISTS idx_files_seen ON files(last_seen_run, media_type)"),
     QStringLiteral(
       "CREATE INDEX IF NOT EXISTS idx_scan_publish_seen "
       "ON scan_publish_files(last_seen_run, media_type)")},
    {QStringLiteral("idx_files_physical_identity"),
     QStringLiteral("idx_scan_publish_physical_identity"),
     QStringLiteral(
       "CREATE INDEX IF NOT EXISTS idx_files_physical_identity "
       "ON files(volume_serial, physical_file_id) "
       "WHERE volume_serial <> 0 AND length(physical_file_id) = 16"),
     QStringLiteral(
       "CREATE INDEX IF NOT EXISTS idx_scan_publish_physical_identity "
       "ON scan_publish_files(volume_serial, physical_file_id) "
       "WHERE volume_serial <> 0 AND length(physical_file_id) = 16")},
    {QStringLiteral("idx_files_invalid_cache_rows"),
     QStringLiteral("idx_scan_publish_invalid_cache_rows"),
     QStringLiteral(
       "CREATE INDEX IF NOT EXISTS idx_files_invalid_cache_rows "
       "ON files(file_id) "
       "WHERE path = '' OR length(path_key) = 0 "
       "OR size_bytes < 0 OR media_type NOT IN (1, 2) "
       "OR length(hash) <> 32"),
     QStringLiteral(
       "CREATE INDEX IF NOT EXISTS idx_scan_publish_invalid_cache_rows "
       "ON scan_publish_files(file_id) "
       "WHERE path = '' OR length(path_key) = 0 "
       "OR size_bytes < 0 OR media_type NOT IN (1, 2) "
       "OR length(hash) <> 32")},
    {QStringLiteral("idx_files_group_active"),
     QStringLiteral("idx_scan_publish_group_active"),
     QStringLiteral(
       "CREATE INDEX IF NOT EXISTS idx_files_group_active "
       "ON files(media_type, hash, size_bytes, width, height) "
       "WHERE typeof(hash) = 'blob' AND length(hash) = 32"),
     QStringLiteral(
       "CREATE INDEX IF NOT EXISTS idx_scan_publish_group_active "
       "ON scan_publish_files(media_type, hash, size_bytes, width, height) "
       "WHERE typeof(hash) = 'blob' AND length(hash) = 32")}};
  for (const V1IndexContract& contract : v1IndexContracts)
  {
    SchemaObjectLayout canonicalDef;
    SchemaObjectLayout stagingDef;
    if (
      !readSchemaObjectLayout(
        db, QStringLiteral("index"), contract.canonicalName, &canonicalDef, errorMessage)
      || !readSchemaObjectLayout(
        db, QStringLiteral("index"), contract.stagingName, &stagingDef, errorMessage))
    {
      return false;
    }
    const bool canonicalOnFiles =
      canonicalDef.present && canonicalDef.owner == QStringLiteral("files");
    const bool canonicalOnStaging =
      canonicalDef.present && canonicalDef.owner == QStringLiteral("scan_publish_files");
    const bool stagingOnFiles = stagingDef.present && stagingDef.owner == QStringLiteral("files");
    const bool stagingOnStaging =
      stagingDef.present && stagingDef.owner == QStringLiteral("scan_publish_files");
    if (
      !((canonicalOnFiles && stagingOnStaging) || (canonicalOnStaging && stagingOnFiles))
      || canonicalDef.sql.isEmpty() || stagingDef.sql.isEmpty()
      || normalizePublicationDefinition(
           canonicalDef.sql, contract.canonicalName, contract.stagingName)
           != normalizePublicationDefinition(
             stagingDef.sql, contract.canonicalName, contract.stagingName)
      || normalizePublicationDefinition(
           canonicalDef.sql, contract.canonicalName, contract.stagingName)
           != normalizePublicationDefinition(
             contract.expectedCanonicalSql, contract.canonicalName, contract.stagingName)
      || normalizePublicationDefinition(
           stagingDef.sql, contract.canonicalName, contract.stagingName)
           != normalizePublicationDefinition(
             contract.expectedStagingSql, contract.canonicalName, contract.stagingName))
    {
      return true;
    }
  }

  struct V1TriggerContract final
  {
    QString canonicalName;
    QString stagingName;
    QString expectedCanonicalSql;
    QString expectedStagingSql;
  };
  const QVector<V1TriggerContract> v1TriggerContracts{
    {QStringLiteral("trg_cache_validation_file_state_insert"),
     QStringLiteral("trg_cache_validation_publish_state_insert"),
     QStringLiteral(
       "CREATE TRIGGER IF NOT EXISTS trg_cache_validation_file_state_insert "
       "AFTER INSERT ON files "
       "WHEN NEW.file_id > 0 "
       "BEGIN INSERT OR IGNORE INTO cache_validation_file_state(file_id,volume_serial) "
       "VALUES(NEW.file_id,COALESCE(NEW.volume_serial,0)); END"),
     QStringLiteral(
       "CREATE TRIGGER IF NOT EXISTS trg_cache_validation_publish_state_insert "
       "AFTER INSERT ON scan_publish_files "
       "WHEN NEW.file_id > 0 "
       "BEGIN INSERT OR IGNORE INTO cache_validation_file_state(file_id,volume_serial) "
       "VALUES(NEW.file_id,COALESCE(NEW.volume_serial,0)); END")},
    {QStringLiteral("trg_cache_validation_file_state_delete"),
     QStringLiteral("trg_cache_validation_publish_state_delete"),
     QStringLiteral(
       "CREATE TRIGGER IF NOT EXISTS trg_cache_validation_file_state_delete "
       "AFTER DELETE ON files "
       "WHEN OLD.file_id > 0 "
       "AND NOT EXISTS(SELECT 1 FROM files WHERE files.file_id=OLD.file_id) "
       "AND NOT EXISTS(SELECT 1 FROM scan_publish_files "
       "WHERE scan_publish_files.file_id=OLD.file_id) "
       "BEGIN DELETE FROM cache_validation_file_state WHERE file_id=OLD.file_id; END"),
     QStringLiteral(
       "CREATE TRIGGER IF NOT EXISTS trg_cache_validation_publish_state_delete "
       "AFTER DELETE ON scan_publish_files "
       "WHEN OLD.file_id > 0 "
       "AND NOT EXISTS(SELECT 1 FROM files WHERE files.file_id=OLD.file_id) "
       "AND NOT EXISTS(SELECT 1 FROM scan_publish_files "
       "WHERE scan_publish_files.file_id=OLD.file_id) "
       "BEGIN DELETE FROM cache_validation_file_state WHERE file_id=OLD.file_id; END")},
    {QStringLiteral("trg_cache_validation_file_state_rekey"),
     QStringLiteral("trg_cache_validation_publish_state_rekey"),
     QStringLiteral(
       "CREATE TRIGGER IF NOT EXISTS trg_cache_validation_file_state_rekey "
       "AFTER UPDATE OF volume_serial ON files "
       "WHEN COALESCE(OLD.volume_serial,0) <> COALESCE(NEW.volume_serial,0) "
       "BEGIN UPDATE cache_validation_file_state "
       "SET volume_serial=COALESCE(NEW.volume_serial,0) WHERE file_id=NEW.file_id; END"),
     QStringLiteral(
       "CREATE TRIGGER IF NOT EXISTS trg_cache_validation_publish_state_rekey "
       "AFTER UPDATE OF volume_serial ON scan_publish_files "
       "WHEN COALESCE(OLD.volume_serial,0) <> COALESCE(NEW.volume_serial,0) "
       "BEGIN UPDATE cache_validation_file_state "
       "SET volume_serial=COALESCE(NEW.volume_serial,0) WHERE file_id=NEW.file_id; END")}};
  for (const V1TriggerContract& triggerContract : v1TriggerContracts)
  {
    SchemaObjectLayout canonicalTrigger;
    SchemaObjectLayout stagingTrigger;
    if (
      !readSchemaObjectLayout(
        db, QStringLiteral("trigger"), triggerContract.canonicalName, &canonicalTrigger,
        errorMessage)
      || !readSchemaObjectLayout(
        db, QStringLiteral("trigger"), triggerContract.stagingName, &stagingTrigger, errorMessage))
    {
      return false;
    }
    const bool canonicalOnFiles =
      canonicalTrigger.present && canonicalTrigger.owner == QStringLiteral("files");
    const bool canonicalOnStaging =
      canonicalTrigger.present && canonicalTrigger.owner == QStringLiteral("scan_publish_files");
    const bool stagingOnFiles =
      stagingTrigger.present && stagingTrigger.owner == QStringLiteral("files");
    const bool stagingOnStaging =
      stagingTrigger.present && stagingTrigger.owner == QStringLiteral("scan_publish_files");
    if (
      !((canonicalOnFiles && stagingOnStaging) || (canonicalOnStaging && stagingOnFiles))
      || canonicalTrigger.sql.isEmpty() || stagingTrigger.sql.isEmpty()
      || normalizePublicationDefinition(
           canonicalTrigger.sql,
           QStringLiteral("files"),
           QStringLiteral("scan_publish_files"),
           triggerContract.canonicalName,
           triggerContract.stagingName)
           != normalizePublicationDefinition(
             stagingTrigger.sql,
             QStringLiteral("files"),
             QStringLiteral("scan_publish_files"),
             triggerContract.canonicalName,
             triggerContract.stagingName)
      || normalizePublicationDefinition(
           canonicalTrigger.sql,
           QStringLiteral("files"),
           QStringLiteral("scan_publish_files"),
           triggerContract.canonicalName,
           triggerContract.stagingName)
           != normalizePublicationDefinition(
             triggerContract.expectedCanonicalSql,
             QStringLiteral("files"),
             QStringLiteral("scan_publish_files"),
             triggerContract.canonicalName,
             triggerContract.stagingName))
    {
      return true;
    }
  }

  const QVector<QPair<QString, QString>> completionTriggerDefinitions{
    {QStringLiteral("trg_scan_completion_queue_session_insert"),
     QStringLiteral(
       "CREATE TRIGGER IF NOT EXISTS trg_scan_completion_queue_session_insert "
       "BEFORE INSERT ON scan_directory_completion_queue "
       "WHEN NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS directory "
       "WHERE directory.id=NEW.directory_id AND directory.session_id=NEW.session_id) "
       "BEGIN SELECT RAISE(ABORT,'completion queue session mismatch'); END")},
    {QStringLiteral("trg_scan_completion_queue_session_update"),
     QStringLiteral(
       "CREATE TRIGGER IF NOT EXISTS trg_scan_completion_queue_session_update "
       "BEFORE UPDATE OF session_id,directory_id ON scan_directory_completion_queue "
       "WHEN NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS directory "
       "WHERE directory.id=NEW.directory_id AND directory.session_id=NEW.session_id) "
       "BEGIN SELECT RAISE(ABORT,'completion queue session mismatch'); END")}};
  for (const auto& triggerDefinition : completionTriggerDefinitions)
  {
    SchemaObjectLayout completionTrigger;
    if (!readSchemaObjectLayout(
          db, QStringLiteral("trigger"), triggerDefinition.first, &completionTrigger, errorMessage))
    {
      return false;
    }
    if (
      !completionTrigger.present
      || completionTrigger.owner != QStringLiteral("scan_directory_completion_queue")
      || normalizeSchemaDefinition(completionTrigger.sql)
           != normalizeSchemaDefinition(triggerDefinition.second))
    {
      return true;
    }
  }

  inspection->valid = true;
  return true;
}

bool queryHasRows(
  QSqlDatabase& db, const QString& sql, bool* hasRows, QString* errorMessage);

bool migrateSchemaV1ToV2(
  QSqlDatabase& db,
  const V1StorageLayoutInspection& inspection,
  QString* errorMessage,
  const std::atomic_bool* cancelToken)
{
  constexpr qint64 kCancelCheckInterval = 4096;
  constexpr qsizetype kMaxMigrationCacheEntries = 250000;

  auto cancellationRequested = [&]() { return cancelToken != nullptr && cancelToken->load(); };
  auto nonNullBlob = [](const QByteArray& value) {
    return value.isNull() ? QByteArray::fromRawData("", 0) : value;
  };
  auto nonNullText = [](const QString& value) {
    return value.isNull() ? QString::fromLatin1("", 0) : value;
  };
  auto execSql = [&](const QString& sql) -> bool {
    QSqlQuery query(db);
    if (query.exec(sql))
    {
      return true;
    }
    setSqlError(query, errorMessage);
    return false;
  };
  auto rollbackTransaction = [&]() {
    QSqlQuery rollbackQuery(db);
    static_cast<void>(rollbackQuery.exec(QStringLiteral("ROLLBACK")));
  };
  auto failWithRollback = [&](const QString& message = {}) -> bool {
    rollbackTransaction();
    if (!message.isEmpty() && errorMessage != nullptr)
    {
      *errorMessage = message;
    }
    return false;
  };
  auto cancelWithRollback = [&]() -> bool {
    rollbackTransaction();
    if (errorMessage != nullptr)
    {
      errorMessage->clear();
    }
    return false;
  };

  if (cancellationRequested())
  {
    if (errorMessage != nullptr)
    {
      errorMessage->clear();
    }
    return false;
  }

  if (!execSql(QStringLiteral("BEGIN IMMEDIATE")))
  {
    return false;
  }

  if (
    !execSql(QStringLiteral(
      "CREATE TABLE file_directories ("
      "dir_id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "dir_path TEXT NOT NULL CHECK(dir_path <> ''),"
      "dir_key BLOB NOT NULL CHECK(typeof(dir_key) = 'blob' AND length(dir_key) > 0)"
      ")"))
    || !execSql(QStringLiteral(
      "CREATE UNIQUE INDEX idx_file_directories_dir_key ON file_directories(dir_key)")))
  {
    return failWithRollback();
  }

  for (const QString& triggerName :
       {QStringLiteral("trg_cache_validation_file_state_insert"),
        QStringLiteral("trg_cache_validation_file_state_delete"),
        QStringLiteral("trg_cache_validation_file_state_rekey"),
        QStringLiteral("trg_cache_validation_publish_state_insert"),
        QStringLiteral("trg_cache_validation_publish_state_delete"),
        QStringLiteral("trg_cache_validation_publish_state_rekey")})
  {
    if (!execSql(QStringLiteral("DROP TRIGGER IF EXISTS %1").arg(triggerName)))
    {
      return failWithRollback();
    }
  }

  QHash<QByteArray, qint64> dirIdCache;
  dirIdCache.reserve(1024);

  auto migrateCanonicalTable = [&](const QString& sourceTable, const QString& stagingTable) -> bool {
    if (!execSql(QStringLiteral(
          "CREATE TABLE %1 ("
          "file_id INTEGER PRIMARY KEY,"
          "dir_id INTEGER NOT NULL DEFAULT 0,"
          "leaf_name TEXT NOT NULL,"
          "hash BLOB NOT NULL CHECK(typeof(hash) = 'blob' AND length(hash) IN (0, 32)),"
          "size_bytes INTEGER NOT NULL,"
          "media_type INTEGER NOT NULL,"
          "width INTEGER NOT NULL DEFAULT -1,"
          "height INTEGER NOT NULL DEFAULT -1,"
          "created_ms INTEGER NOT NULL DEFAULT 0,"
          "modified_ms INTEGER NOT NULL DEFAULT 0,"
          "accessed_ms INTEGER NOT NULL DEFAULT 0,"
          "volume_serial INTEGER NOT NULL DEFAULT 0,"
          "physical_file_id BLOB NOT NULL DEFAULT X'' "
          "CHECK(typeof(physical_file_id) = 'blob' AND length(physical_file_id) IN (0, 16)),"
          "change_time_100ns INTEGER NOT NULL DEFAULT 0,"
          "link_count INTEGER NOT NULL DEFAULT 0,"
          "reparse_tag INTEGER NOT NULL DEFAULT 0,"
          "attributes INTEGER NOT NULL DEFAULT 0,"
          "last_seen_run INTEGER NOT NULL DEFAULT 0,"
          "discovery_session_id INTEGER NOT NULL DEFAULT 0,"
          "first_indexed_ms INTEGER NOT NULL DEFAULT 0 CHECK(first_indexed_ms >= 0),"
          "last_attempt_ms INTEGER NOT NULL DEFAULT 0 CHECK(last_attempt_ms >= 0),"
          "last_successful_ms INTEGER NOT NULL DEFAULT 0 CHECK(last_successful_ms >= 0),"
          "last_manual_run_id INTEGER NOT NULL DEFAULT 0 CHECK(last_manual_run_id >= 0)"
          ")")
                   .arg(stagingTable)))
    {
      return false;
    }

    bool cancelled = false;
    {
      QSqlQuery lookupDir(db);
      QSqlQuery insertDir(db);
      QSqlQuery select(db);
      QSqlQuery insert(db);
      select.setForwardOnly(true);
      if (
        !lookupDir.prepare(
          QStringLiteral("SELECT dir_id FROM file_directories WHERE dir_key = ? LIMIT 1"))
        || !insertDir.prepare(QStringLiteral(
          "INSERT OR IGNORE INTO file_directories(dir_path, dir_key) VALUES(?, ?)"))
        || !select.prepare(QStringLiteral(
          "SELECT f.file_id, f.path, f.hash, f.size_bytes, f.media_type, f.width, f.height, "
          "f.created_ms, f.modified_ms, f.accessed_ms, f.volume_serial, f.physical_file_id, "
          "f.change_time_100ns, f.link_count, f.reparse_tag, f.attributes, f.last_seen_run, "
          "f.discovery_session_id, "
          "COALESCE(vs.first_indexed_ms, 0), COALESCE(vs.last_attempt_ms, 0), "
          "COALESCE(vs.last_successful_ms, 0), COALESCE(vs.last_manual_run_id, 0) "
          "FROM %1 AS f "
          "LEFT JOIN cache_validation_file_state AS vs ON vs.file_id = f.file_id")
                             .arg(sourceTable))
        || !insert.prepare(QStringLiteral(
          "INSERT INTO %1("
          "file_id, dir_id, leaf_name, hash, size_bytes, media_type, width, height, "
          "created_ms, modified_ms, accessed_ms, volume_serial, physical_file_id, "
          "change_time_100ns, link_count, reparse_tag, attributes, last_seen_run, "
          "discovery_session_id, first_indexed_ms, last_attempt_ms, last_successful_ms, "
          "last_manual_run_id) "
          "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")
                             .arg(stagingTable)))
      {
        setSqlError(
          select.lastError().isValid()
            ? select
            : (insert.lastError().isValid()
                 ? insert
                 : (lookupDir.lastError().isValid() ? lookupDir : insertDir)),
          errorMessage);
        return false;
      }

      if (!select.exec())
      {
        setSqlError(select, errorMessage);
        return false;
      }

      qint64 processedRows = 0;
      qint64 nextInvalidDirId = -1;
      while (select.next())
      {
        if ((processedRows % kCancelCheckInterval) == 0 && cancellationRequested())
        {
          cancelled = true;
          break;
        }
        ++processedRows;

        const QString rawPath = select.value(1).toString();
        qint64 dirId = 0;
        QString leafName;
        const auto split = splitCanonicalFilePath(rawPath);
        if (!split)
        {
          dirId = nextInvalidDirId--;
          leafName = QString::fromLatin1("", 0);
        }
        else
        {
          leafName = nonNullText(split->leafName);
          const auto cached = dirIdCache.constFind(split->dirKey);
          if (cached != dirIdCache.cend())
          {
            dirId = cached.value();
          }
          else
          {
            lookupDir.bindValue(0, split->dirKey);
            if (!lookupDir.exec())
            {
              setSqlError(lookupDir, errorMessage);
              return false;
            }
            if (lookupDir.next())
            {
              dirId = lookupDir.value(0).toLongLong();
            }
            lookupDir.finish();
            if (dirId <= 0)
            {
              insertDir.bindValue(0, split->dirPath);
              insertDir.bindValue(1, split->dirKey);
              if (!insertDir.exec())
              {
                setSqlError(insertDir, errorMessage);
                return false;
              }
              insertDir.finish();
              lookupDir.bindValue(0, split->dirKey);
              if (!lookupDir.exec() || !lookupDir.next())
              {
                setSqlError(lookupDir, errorMessage);
                return false;
              }
              dirId = lookupDir.value(0).toLongLong();
              lookupDir.finish();
            }
            if (dirId <= 0)
            {
              if (errorMessage != nullptr)
              {
                *errorMessage = QStringLiteral("Failed to resolve directory id during v1->v2 migration.");
              }
              return false;
            }
            if (dirIdCache.size() < kMaxMigrationCacheEntries)
            {
              dirIdCache.insert(split->dirKey, dirId);
            }
          }
        }

        insert.bindValue(0, select.value(0));
        insert.bindValue(1, dirId);
        insert.bindValue(2, leafName);
        insert.bindValue(3, nonNullBlob(select.value(2).toByteArray()));
        insert.bindValue(4, select.value(3));
        insert.bindValue(5, select.value(4));
        insert.bindValue(6, select.value(5));
        insert.bindValue(7, select.value(6));
        insert.bindValue(8, select.value(7));
        insert.bindValue(9, select.value(8));
        insert.bindValue(10, select.value(9));
        insert.bindValue(11, select.value(10));
        insert.bindValue(12, nonNullBlob(select.value(11).toByteArray()));
        insert.bindValue(13, select.value(12));
        insert.bindValue(14, select.value(13));
        insert.bindValue(15, select.value(14));
        insert.bindValue(16, select.value(15));
        insert.bindValue(17, select.value(16));
        insert.bindValue(18, select.value(17));
        insert.bindValue(19, select.value(18));
        insert.bindValue(20, select.value(19));
        insert.bindValue(21, select.value(20));
        insert.bindValue(22, select.value(21));
        if (!insert.exec())
        {
          setSqlError(insert, errorMessage);
          return false;
        }
      }
      if (!cancelled && select.lastError().isValid())
      {
        setSqlError(select, errorMessage);
        return false;
      }
    }
    if (cancelled)
    {
      return false;
    }

    if (
      !execSql(QStringLiteral("DROP TABLE %1").arg(sourceTable))
      || !execSql(QStringLiteral("ALTER TABLE %1 RENAME TO %2").arg(stagingTable, sourceTable)))
    {
      return false;
    }
    return true;
  };

  if (
    !migrateCanonicalTable(QStringLiteral("files"), QStringLiteral("files_v2_migration"))
    || !migrateCanonicalTable(
      QStringLiteral("scan_publish_files"), QStringLiteral("scan_publish_files_v2_migration")))
  {
    return cancellationRequested() ? cancelWithRollback() : failWithRollback();
  }

  if (!execSql(QStringLiteral("DROP TABLE cache_validation_file_state")))
  {
    return failWithRollback();
  }

  if (
    !executeSchemaIndexStatements(db, canonicalPublicationIndexStatements(), errorMessage)
    || !executeSchemaIndexStatements(db, scanPublishIndexStatements(), errorMessage))
  {
    return failWithRollback();
  }

  // Migrate scan_stage_files to normalized (dir_id, leaf_name).
  if (!execSql(QStringLiteral(
        "CREATE TABLE scan_stage_files_v2_migration ("
        "dir_id INTEGER NOT NULL,"
        "leaf_name TEXT NOT NULL,"
        "hash BLOB NOT NULL CHECK(typeof(hash) = 'blob' AND length(hash) IN (0, 32)),"
        "size_bytes INTEGER NOT NULL,"
        "media_type INTEGER NOT NULL,"
        "width INTEGER NOT NULL DEFAULT -1,"
        "height INTEGER NOT NULL DEFAULT -1,"
        "created_ms INTEGER NOT NULL DEFAULT 0,"
        "modified_ms INTEGER NOT NULL DEFAULT 0,"
        "accessed_ms INTEGER NOT NULL DEFAULT 0,"
        "volume_serial INTEGER NOT NULL DEFAULT 0,"
        "physical_file_id BLOB NOT NULL DEFAULT X'' "
        "CHECK(typeof(physical_file_id) = 'blob' AND length(physical_file_id) IN (0, 16)),"
        "change_time_100ns INTEGER NOT NULL DEFAULT 0,"
        "link_count INTEGER NOT NULL DEFAULT 0,"
        "reparse_tag INTEGER NOT NULL DEFAULT 0,"
        "attributes INTEGER NOT NULL DEFAULT 0,"
        "last_seen_run INTEGER NOT NULL,"
        "skip_reason INTEGER NOT NULL DEFAULT 0,"
        "cloud_verified INTEGER NOT NULL DEFAULT 0 CHECK(cloud_verified IN(0,1)),"
        "discovery_session_id INTEGER NOT NULL DEFAULT 0,"
        "PRIMARY KEY(last_seen_run, dir_id, leaf_name),"
        "FOREIGN KEY(last_seen_run) REFERENCES scan_runs(id) ON DELETE CASCADE"
        ")")))
  {
    return failWithRollback();
  }
  {
    QSqlQuery lookupDir(db);
    QSqlQuery insertDir(db);
    QSqlQuery select(db);
    QSqlQuery insert(db);
    select.setForwardOnly(true);
    if (
      !lookupDir.prepare(
        QStringLiteral("SELECT dir_id FROM file_directories WHERE dir_key = ? LIMIT 1"))
      || !insertDir.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO file_directories(dir_path, dir_key) VALUES(?, ?)"))
      || !select.prepare(QStringLiteral(
        "SELECT path, hash, size_bytes, media_type, width, height, created_ms, modified_ms, "
        "accessed_ms, volume_serial, physical_file_id, change_time_100ns, link_count, "
        "reparse_tag, attributes, last_seen_run, skip_reason, cloud_verified, discovery_session_id "
        "FROM scan_stage_files"))
      || !insert.prepare(QStringLiteral(
        "INSERT INTO scan_stage_files_v2_migration("
        "dir_id, leaf_name, hash, size_bytes, media_type, width, height, created_ms, modified_ms, "
        "accessed_ms, volume_serial, physical_file_id, change_time_100ns, link_count, "
        "reparse_tag, attributes, last_seen_run, skip_reason, cloud_verified, discovery_session_id) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)")))
    {
      setSqlError(
        select.lastError().isValid()
          ? select
          : (insert.lastError().isValid()
               ? insert
               : (lookupDir.lastError().isValid() ? lookupDir : insertDir)),
        errorMessage);
      return failWithRollback();
    }
    if (!select.exec())
    {
      setSqlError(select, errorMessage);
      return failWithRollback();
    }
    qint64 processedRows = 0;
    qint64 nextInvalidStageDirId = -1;
    while (select.next())
    {
      if ((processedRows % kCancelCheckInterval) == 0 && cancellationRequested())
      {
        select.finish();
        return cancelWithRollback();
      }
      ++processedRows;

      const QString rawPath = select.value(0).toString();
      qint64 dirId = 0;
      QString leafName;
      const auto split = splitCanonicalFilePath(rawPath);
      if (!split)
      {
        dirId = nextInvalidStageDirId--;
        leafName = QString::fromLatin1("", 0);
      }
      else
      {
        leafName = nonNullText(split->leafName);
        const auto cached = dirIdCache.constFind(split->dirKey);
        if (cached != dirIdCache.cend())
        {
          dirId = cached.value();
        }
        else
        {
          lookupDir.bindValue(0, split->dirKey);
          if (!lookupDir.exec())
          {
            setSqlError(lookupDir, errorMessage);
            return failWithRollback();
          }
          if (lookupDir.next())
          {
            dirId = lookupDir.value(0).toLongLong();
          }
          lookupDir.finish();
          if (dirId <= 0)
          {
            insertDir.bindValue(0, split->dirPath);
            insertDir.bindValue(1, split->dirKey);
            if (!insertDir.exec())
            {
              setSqlError(insertDir, errorMessage);
              return failWithRollback();
            }
            insertDir.finish();
            lookupDir.bindValue(0, split->dirKey);
            if (!lookupDir.exec() || !lookupDir.next())
            {
              setSqlError(lookupDir, errorMessage);
              return failWithRollback();
            }
            dirId = lookupDir.value(0).toLongLong();
            lookupDir.finish();
          }
          if (dirId <= 0)
          {
            return failWithRollback(
              QStringLiteral("Failed to resolve staged directory id during v1->v2 migration."));
          }
          if (dirIdCache.size() < kMaxMigrationCacheEntries)
          {
            dirIdCache.insert(split->dirKey, dirId);
          }
        }
      }

      insert.bindValue(0, dirId);
      insert.bindValue(1, leafName);
      insert.bindValue(2, nonNullBlob(select.value(1).toByteArray()));
      insert.bindValue(3, select.value(2));
      insert.bindValue(4, select.value(3));
      insert.bindValue(5, select.value(4));
      insert.bindValue(6, select.value(5));
      insert.bindValue(7, select.value(6));
      insert.bindValue(8, select.value(7));
      insert.bindValue(9, select.value(8));
      insert.bindValue(10, select.value(9));
      insert.bindValue(11, nonNullBlob(select.value(10).toByteArray()));
      insert.bindValue(12, select.value(11));
      insert.bindValue(13, select.value(12));
      insert.bindValue(14, select.value(13));
      insert.bindValue(15, select.value(14));
      insert.bindValue(16, select.value(15));
      insert.bindValue(17, select.value(16));
      insert.bindValue(18, select.value(17));
      insert.bindValue(19, select.value(18));
      if (!insert.exec())
      {
        setSqlError(insert, errorMessage);
        return failWithRollback();
      }
    }
    if (select.lastError().isValid())
    {
      setSqlError(select, errorMessage);
      return failWithRollback();
    }
  }
  if (
    !execSql(QStringLiteral("DROP TABLE scan_stage_files"))
    || !execSql(
      QStringLiteral("ALTER TABLE scan_stage_files_v2_migration RENAME TO scan_stage_files"))
    || !execSql(QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_stage_group "
      "ON scan_stage_files(last_seen_run, media_type, hash, size_bytes, width, height) "
      "WHERE typeof(hash) = 'blob' AND length(hash) = 32"))
    || !execSql(QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_stage_skip "
      "ON scan_stage_files(last_seen_run, skip_reason, dir_id, leaf_name)"))
    || !execSql(QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_stage_physical_identity "
      "ON scan_stage_files(last_seen_run, volume_serial, physical_file_id) "
      "WHERE volume_serial <> 0 AND length(physical_file_id) = 16")))
  {
    return failWithRollback();
  }

  dirIdCache.clear();
  dirIdCache.squeeze();

  if (inspection.needsMembershipMigration)
  {
    if (
      !execSql(QStringLiteral(
        "CREATE TABLE scan_discovery_membership_prefixes ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "session_id INTEGER NOT NULL,"
        "dir_key TEXT NOT NULL COLLATE BINARY,"
        "UNIQUE(session_id, dir_key),"
        "UNIQUE(session_id, id),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE"
        ")"))
      || !execSql(QStringLiteral(
        "CREATE TABLE scan_discovery_candidate_membership_v2_migration ("
        "session_id INTEGER NOT NULL,"
        "prefix_id INTEGER NOT NULL,"
        "leaf_hash BLOB NOT NULL CHECK(typeof(leaf_hash) = 'blob' AND length(leaf_hash) = 16),"
        "plan_generation INTEGER NOT NULL DEFAULT 0 CHECK(plan_generation >= 0),"
        "checked_generation INTEGER NOT NULL DEFAULT 0 CHECK(checked_generation >= 0),"
        "PRIMARY KEY(session_id, prefix_id, leaf_hash),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE,"
        "FOREIGN KEY(session_id, prefix_id) "
        "REFERENCES scan_discovery_membership_prefixes(session_id, id) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
    {
      return failWithRollback();
    }

    {
      QSqlQuery select(db);
      QSqlQuery insertPrefix(db);
      QSqlQuery lookupPrefix(db);
      QSqlQuery insertMembership(db);
      select.setForwardOnly(true);
      if (
        !select.prepare(QStringLiteral(
          "SELECT session_id, path_key, plan_generation, checked_generation "
          "FROM scan_discovery_candidate_membership ORDER BY session_id, path_key"))
        || !insertPrefix.prepare(QStringLiteral(
          "INSERT OR IGNORE INTO scan_discovery_membership_prefixes(session_id, dir_key) "
          "VALUES(?, ?)"))
        || !lookupPrefix.prepare(QStringLiteral(
          "SELECT id FROM scan_discovery_membership_prefixes WHERE session_id = ? AND dir_key = ?"))
        || !insertMembership.prepare(QStringLiteral(
          "INSERT INTO scan_discovery_candidate_membership_v2_migration("
          "session_id, prefix_id, leaf_hash, plan_generation, checked_generation) "
          "VALUES(?, ?, ?, ?, ?) "
          "ON CONFLICT(session_id, prefix_id, leaf_hash) DO UPDATE SET "
          "plan_generation = MAX(plan_generation, excluded.plan_generation), "
          "checked_generation = MAX(checked_generation, excluded.checked_generation)")))
      {
        setSqlError(
          select.lastError().isValid()
            ? select
            : (insertMembership.lastError().isValid()
                 ? insertMembership
                 : (lookupPrefix.lastError().isValid() ? lookupPrefix : insertPrefix)),
          errorMessage);
        return failWithRollback();
      }
      if (!select.exec())
      {
        setSqlError(select, errorMessage);
        return failWithRollback();
      }

      qint64 currentSessionId = -1;
      QHash<QString, qint64> prefixIdCache;
      qint64 processedRows = 0;
      while (select.next())
      {
        if ((processedRows % kCancelCheckInterval) == 0 && cancellationRequested())
        {
          select.finish();
          return cancelWithRollback();
        }
        ++processedRows;

        const qint64 sessionId = select.value(0).toLongLong();
        if (sessionId != currentSessionId)
        {
          currentSessionId = sessionId;
          prefixIdCache.clear();
        }
        const QByteArray pathKey = select.value(1).toByteArray();
        const CompactMembershipKey parts = compactMembershipKeyForPathKey(pathKey);
        const QString safeDirKey = nonNullText(parts.dirKey);

        qint64 prefixId = 0;
        const auto cached = prefixIdCache.constFind(safeDirKey);
        if (cached != prefixIdCache.cend())
        {
          prefixId = cached.value();
        }
        else
        {
          insertPrefix.bindValue(0, sessionId);
          insertPrefix.bindValue(1, safeDirKey);
          if (!insertPrefix.exec())
          {
            setSqlError(insertPrefix, errorMessage);
            return failWithRollback();
          }
          insertPrefix.finish();
          lookupPrefix.bindValue(0, sessionId);
          lookupPrefix.bindValue(1, safeDirKey);
          if (!lookupPrefix.exec() || !lookupPrefix.next())
          {
            setSqlError(lookupPrefix, errorMessage);
            return failWithRollback();
          }
          prefixId = lookupPrefix.value(0).toLongLong();
          lookupPrefix.finish();
          if (prefixId <= 0)
          {
            return failWithRollback(
              QStringLiteral("Failed to resolve membership prefix id during v1->v2 migration."));
          }
          if (prefixIdCache.size() < kMaxMigrationCacheEntries)
          {
            prefixIdCache.insert(safeDirKey, prefixId);
          }
        }

        insertMembership.bindValue(0, sessionId);
        insertMembership.bindValue(1, prefixId);
        insertMembership.bindValue(2, parts.leafHash);
        insertMembership.bindValue(3, select.value(2));
        insertMembership.bindValue(4, select.value(3));
        if (!insertMembership.exec())
        {
          setSqlError(insertMembership, errorMessage);
          return failWithRollback();
        }
      }
      if (select.lastError().isValid())
      {
        setSqlError(select, errorMessage);
        return failWithRollback();
      }
    }

    if (
      !execSql(QStringLiteral("DROP TABLE scan_discovery_candidate_membership"))
      || !execSql(QStringLiteral(
        "ALTER TABLE scan_discovery_candidate_membership_v2_migration "
        "RENAME TO scan_discovery_candidate_membership"))
      || !execSql(QStringLiteral(
        "DELETE FROM scan_discovery_gc_cursor "
        "WHERE table_name = 'scan_discovery_candidate_membership'")))
    {
      return failWithRollback();
    }
  }

  if (inspection.needsSpoolMigration)
  {
    bool hasUnmigratableSpoolRows = false;
    if (!queryHasRows(
          db,
          QStringLiteral(
            "SELECT 1 FROM scan_discovery_file_spool "
            "WHERE NOT ("
            "(leaf_key IS NOT NULL AND length(leaf_key) > 0 AND leaf_name IS NOT NULL) "
            "OR ((leaf_key IS NULL OR length(leaf_key) = 0) "
            "AND path_key IS NOT NULL AND length(path_key) > 0 AND relative_path IS NOT NULL)"
            ") LIMIT 1"),
          &hasUnmigratableSpoolRows,
          errorMessage))
    {
      return failWithRollback();
    }
    if (hasUnmigratableSpoolRows)
    {
      return failWithRollback(QStringLiteral(
        "Legacy scan_discovery_file_spool contains malformed rows that cannot be migrated."));
    }

    if (
      !execSql(QStringLiteral(
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_scan_discovery_dirs_session_id "
        "ON scan_discovery_dirs(session_id, id)"))
      || !execSql(QStringLiteral(
        "CREATE TABLE scan_discovery_file_spool_v2_migration ("
        "session_id INTEGER NOT NULL,"
        "directory_id INTEGER NOT NULL,"
        "entry_kind INTEGER NOT NULL DEFAULT 0 CHECK(entry_kind IN (0, 1)),"
        "entry_key BLOB NOT NULL CHECK(typeof(entry_key) = 'blob' AND length(entry_key) > 0),"
        "relative_path TEXT,"
        "leaf_name TEXT,"
        "volume_serial BLOB NOT NULL "
        "CHECK(typeof(volume_serial) = 'blob' AND length(volume_serial) = 8),"
        "file_id BLOB NOT NULL CHECK(typeof(file_id) = 'blob' AND length(file_id) = 16),"
        "parent_volume_serial BLOB NOT NULL "
        "CHECK(typeof(parent_volume_serial) = 'blob' AND length(parent_volume_serial) = 8),"
        "parent_file_id BLOB NOT NULL "
        "CHECK(typeof(parent_file_id) = 'blob' AND length(parent_file_id) = 16),"
        "media_type INTEGER NOT NULL DEFAULT 0 CHECK(media_type BETWEEN 0 AND 2),"
        "size_bytes INTEGER NOT NULL DEFAULT 0 CHECK(size_bytes >= 0),"
        "file_created_ms INTEGER NOT NULL DEFAULT 0,"
        "file_modified_ms INTEGER NOT NULL DEFAULT 0,"
        "file_accessed_ms INTEGER NOT NULL DEFAULT 0,"
        "attributes INTEGER NOT NULL DEFAULT 0,"
        "reparse_tag INTEGER NOT NULL DEFAULT 0,"
        "created_ms INTEGER NOT NULL,"
        "updated_ms INTEGER NOT NULL,"
        "PRIMARY KEY(session_id, directory_id, entry_kind, entry_key),"
        "CHECK((entry_kind = 0 AND leaf_name IS NOT NULL) "
        "OR (entry_kind = 1 AND relative_path IS NOT NULL)),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE,"
        "FOREIGN KEY(session_id, directory_id) "
        "REFERENCES scan_discovery_dirs(session_id, id) ON DELETE CASCADE"
        ") WITHOUT ROWID"))
      || !execSql(QStringLiteral(
        "INSERT INTO scan_discovery_file_spool_v2_migration("
        "session_id, directory_id, entry_kind, entry_key, relative_path, leaf_name, "
        "volume_serial, file_id, parent_volume_serial, parent_file_id, "
        "media_type, size_bytes, file_created_ms, file_modified_ms, file_accessed_ms, "
        "attributes, reparse_tag, created_ms, updated_ms) "
        "SELECT session_id, directory_id, 0, leaf_key, NULL, leaf_name, "
        "volume_serial, file_id, parent_volume_serial, parent_file_id, "
        "media_type, size_bytes, file_created_ms, file_modified_ms, file_accessed_ms, "
        "attributes, reparse_tag, created_ms, updated_ms "
        "FROM scan_discovery_file_spool "
        "WHERE leaf_key IS NOT NULL AND length(leaf_key) > 0 AND leaf_name IS NOT NULL"))
      || !execSql(QStringLiteral(
        "INSERT INTO scan_discovery_file_spool_v2_migration("
        "session_id, directory_id, entry_kind, entry_key, relative_path, leaf_name, "
        "volume_serial, file_id, parent_volume_serial, parent_file_id, "
        "media_type, size_bytes, file_created_ms, file_modified_ms, file_accessed_ms, "
        "attributes, reparse_tag, created_ms, updated_ms) "
        "SELECT session_id, directory_id, 1, path_key, relative_path, NULL, "
        "volume_serial, file_id, parent_volume_serial, parent_file_id, "
        "media_type, size_bytes, file_created_ms, file_modified_ms, file_accessed_ms, "
        "attributes, reparse_tag, created_ms, updated_ms "
        "FROM scan_discovery_file_spool "
        "WHERE (leaf_key IS NULL OR length(leaf_key) = 0) "
        "AND path_key IS NOT NULL AND length(path_key) > 0 AND relative_path IS NOT NULL"))
      || !execSql(QStringLiteral("DROP TABLE scan_discovery_file_spool"))
      || !execSql(QStringLiteral(
        "ALTER TABLE scan_discovery_file_spool_v2_migration RENAME TO scan_discovery_file_spool"))
      || !execSql(QStringLiteral(
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_scan_discovery_file_spool_full_path_unique "
        "ON scan_discovery_file_spool(session_id, entry_key) WHERE entry_kind = 1"))
      || !execSql(QStringLiteral(
        "DELETE FROM scan_discovery_gc_cursor WHERE table_name = 'scan_discovery_file_spool'")))
    {
      return failWithRollback();
    }
  }

  QStringList fkCheckTables{QStringLiteral("scan_stage_files")};
  if (inspection.needsMembershipMigration)
  {
    fkCheckTables.push_back(QStringLiteral("scan_discovery_membership_prefixes"));
    fkCheckTables.push_back(QStringLiteral("scan_discovery_candidate_membership"));
  }
  if (inspection.needsSpoolMigration)
  {
    fkCheckTables.push_back(QStringLiteral("scan_discovery_file_spool"));
  }
  for (const QString& table : fkCheckTables)
  {
    bool hasFkViolation = false;
    if (!queryHasRows(
          db,
          QStringLiteral("PRAGMA foreign_key_check(%1)").arg(table),
          &hasFkViolation,
          errorMessage))
    {
      return failWithRollback();
    }
    if (hasFkViolation)
    {
      return failWithRollback(
        QStringLiteral("Foreign-key check failed for table '%1' after v1->v2 migration.").arg(table));
    }
  }

  bool migratedLayoutValid = false;
  if (!currentStorageLayoutIsValid(db, &migratedLayoutValid, errorMessage))
  {
    return failWithRollback();
  }
  if (!migratedLayoutValid)
  {
    return failWithRollback(
      QStringLiteral("The migrated v2 database failed storage-layout verification."));
  }

  if (cancellationRequested())
  {
    return cancelWithRollback();
  }

  if (
    !writeDatabaseSchemaVersion(db, kCurrentDatabaseSchemaVersion, errorMessage)
    || !execSql(QStringLiteral("COMMIT")))
  {
    return failWithRollback();
  }
  return true;
}

QString validRecoverableFileWhereClause()
{
  return QStringLiteral(
    "files.dir_id > 0 "
    "AND files.leaf_name IS NOT NULL AND files.leaf_name <> '' "
    "AND files.size_bytes >= 0 "
    "AND files.media_type IN (1, 2) "
    "AND typeof(files.hash) = 'blob' AND length(files.hash) = 32");
}

QString unfinishedRunWhereClause()
{
  return QStringLiteral(
    "files.last_seen_run IN (SELECT id FROM scan_runs WHERE finished_ms = 0)");
}

QString unfinishedNonPartialRunWhereClause()
{
  return QStringLiteral(
    "files.last_seen_run IN (SELECT id FROM scan_runs "
    "WHERE finished_ms = 0 AND is_partial = 0)");
}

QString missingRunWhereClause()
{
  // files.last_seen_run is NOT NULL in the current schema. Keep this as a
  // separate predicate so the normal unfinished-run path can use idx_files_seen
  // and the exceptional missing-run path is only touched when preflight finds one.
  return QStringLiteral("files.last_seen_run NOT IN (SELECT id FROM scan_runs)");
}

QString missingRunPreflightSql()
{
  // Loose index scan over idx_files_seen that skips whole contiguous integer
  // scan_runs ranges in one step: O(islands) seeks on files even if run ids
  // become dense/per-file, with zero full-table scans or temp B-trees.
  // No INDEXED BY: the seen index does not exist yet on a fresh database and carries
  // the staging name after a publication swap.
  // MIN skips NULL: the baseline column is NOT NULL. A version-0 foreign table can still
  // reach this query with NULLs; they are not reported, and the layout gate then sends
  // that file to the clean reset.
  return QStringLiteral(
    "WITH RECURSIVE seen(run) AS ("
    "SELECT MIN(last_seen_run) FROM files "
    "UNION ALL "
    "SELECT ("
    "SELECT MIN(last_seen_run) FROM files "
    "WHERE last_seen_run > COALESCE("
    "(SELECT e.id FROM scan_runs AS e "
    "WHERE typeof(seen.run) = 'integer' AND e.id >= seen.run "
    "AND (e.id = 9223372036854775807 "
    "OR NOT EXISTS (SELECT 1 FROM scan_runs AS n WHERE n.id = e.id + 1)) "
    "ORDER BY e.id ASC LIMIT 1), "
    "seen.run)) "
    "FROM seen "
    "WHERE seen.run IS NOT NULL "
    "AND EXISTS (SELECT 1 FROM scan_runs WHERE scan_runs.id = seen.run)) "
    "SELECT 1 FROM seen WHERE run IS NOT NULL "
    "AND NOT EXISTS (SELECT 1 FROM scan_runs WHERE scan_runs.id = seen.run) "
    "LIMIT 1");
}

bool queryHasRows(
  QSqlDatabase& db, const QString& sql, bool* hasRows, QString* errorMessage)
{
  if (hasRows != nullptr)
  {
    *hasRows = false;
  }

  QSqlQuery query(db);
  query.setForwardOnly(true);
  if (!query.exec(sql))
  {
    setSqlError(query, errorMessage);
    return false;
  }

  if (query.next())
  {
    if (hasRows != nullptr)
    {
      *hasRows = true;
    }
    return true;
  }
  if (query.lastError().isValid())
  {
    setSqlError(query, errorMessage);
    return false;
  }
  return true;
}

bool deleteUnrecoverableIncompleteRows(
  QSqlDatabase& db,
  const bool hasUnfinishedRuns,
  const bool hasMissingRuns,
  QString* errorMessage)
{
  const auto deleteInvalidRowsFor = [&](const QString& whereClause) {
    QSqlQuery deleteQuery(db);
    const QString deleteSql = QStringLiteral("DELETE FROM files WHERE ") + whereClause
                              + QStringLiteral(" AND NOT (") + validRecoverableFileWhereClause()
                              + QStringLiteral(")");
    if (!deleteQuery.exec(deleteSql))
    {
      setSqlError(deleteQuery, errorMessage);
      return false;
    }
    return true;
  };

  if (hasUnfinishedRuns && !deleteInvalidRowsFor(unfinishedRunWhereClause()))
  {
    return false;
  }
  if (hasMissingRuns && !deleteInvalidRowsFor(missingRunWhereClause()))
  {
    return false;
  }
  return true;
}

bool probeRecoverableRows(
  QSqlDatabase& db,
  const QString& whereClause,
  const qint64 rowLimit,
  qint64* rowCount,
  QString* errorMessage,
  const std::function<bool()>& cancellationRequested)
{
  if (rowCount != nullptr)
  {
    *rowCount = 0;
  }

  QSqlQuery probeQuery(db);
  probeQuery.setForwardOnly(true);
  const QString probeSql = QStringLiteral("SELECT 1 FROM files WHERE ")
                           + validRecoverableFileWhereClause() + QStringLiteral(" AND ")
                           + whereClause + QStringLiteral(" LIMIT ?");
  if (!probeQuery.prepare(probeSql))
  {
    setSqlError(probeQuery, errorMessage);
    return false;
  }
  probeQuery.bindValue(0, rowLimit);
  if (!probeQuery.exec())
  {
    setSqlError(probeQuery, errorMessage);
    return false;
  }

  qint64 count = 0;
  while (probeQuery.next())
  {
    if (cancellationRequested())
    {
      probeQuery.finish();
      return false;
    }
    ++count;
  }
  if (probeQuery.lastError().isValid())
  {
    setSqlError(probeQuery, errorMessage);
    return false;
  }
  if (rowCount != nullptr)
  {
    *rowCount = count;
  }
  return true;
}

bool recoverFilesFromIncompleteRuns(
  QSqlDatabase& db, QString* errorMessage, const std::atomic_bool* cancelToken)
{
  auto cancellationRequested = [&]() { return cancelToken != nullptr && cancelToken->load(); };
  auto cancelRecovery = [&]() -> bool {
    if (errorMessage != nullptr)
    {
      errorMessage->clear();
    }
    return false;
  };

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
  StartupRecoveryTestStats recoveryStats;
  const auto reportStats = [&]() { reportStartupRecoveryTestStats(recoveryStats); };
#else
  const auto reportStats = []() {};
#endif

  if (cancellationRequested())
  {
    return cancelRecovery();
  }

  bool hasUnfinishedRuns = false;
  if (!queryHasRows(
        db,
        QStringLiteral("SELECT 1 FROM scan_runs WHERE finished_ms = 0 LIMIT 1"),
        &hasUnfinishedRuns,
        errorMessage))
  {
    return false;
  }
#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
  recoveryStats.unfinishedRunPreflightChecked = true;
  recoveryStats.unfinishedRunPreflightFound = hasUnfinishedRuns;
#endif

  if (cancellationRequested())
  {
    return cancelRecovery();
  }

  bool hasMissingRuns = false;
  if (!queryHasRows(db, missingRunPreflightSql(), &hasMissingRuns, errorMessage))
  {
    return false;
  }
#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
  recoveryStats.missingRunPreflightChecked = true;
  recoveryStats.missingRunPreflightFound = hasMissingRuns;
#endif

  if (!hasUnfinishedRuns && !hasMissingRuns)
  {
#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
    recoveryStats.fullFilesCleanupSkipped = true;
#endif
    reportStats();
    return true;
  }

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
  recoveryStats.fullFilesCleanupAttempted = true;
#endif
  if (!deleteUnrecoverableIncompleteRows(db, hasUnfinishedRuns, hasMissingRuns, errorMessage))
  {
    return false;
  }

  if (cancellationRequested())
  {
    return cancelRecovery();
  }

  qint64 recoverableRowCount = 0;
  const auto probeRows = [&](const QString& whereClause) {
    const qint64 remainingRows = kMaxStartupIncompleteRunRecoveryRows + 1 - recoverableRowCount;
    if (remainingRows <= 0)
    {
      return true;
    }
    qint64 rows = 0;
    if (!probeRecoverableRows(
          db, whereClause, remainingRows, &rows, errorMessage, cancellationRequested))
    {
      return false;
    }
    recoverableRowCount += rows;
    return true;
  };

  if (
    (hasUnfinishedRuns && !probeRows(unfinishedNonPartialRunWhereClause()))
    || (recoverableRowCount <= kMaxStartupIncompleteRunRecoveryRows && hasMissingRuns
        && !probeRows(missingRunWhereClause())))
  {
    return cancellationRequested() ? cancelRecovery() : false;
  }

  if (recoverableRowCount > kMaxStartupIncompleteRunRecoveryRows)
  {
    reportStats();
    return true;
  }

  if (recoverableRowCount <= 0)
  {
    reportStats();
    return true;
  }

  if (cancellationRequested())
  {
    return cancelRecovery();
  }

  if (!db.transaction())
  {
    setDatabaseError(db, errorMessage);
    return false;
  }

  QSqlQuery insertRunQuery(db);
  if (!insertRunQuery.prepare(QStringLiteral(
        "INSERT INTO scan_runs(started_ms, finished_ms, media_mode) VALUES(?, ?, ?)")))
  {
    setSqlError(insertRunQuery, errorMessage);
    db.rollback();
    return false;
  }
  insertRunQuery.bindValue(0, 0);
  insertRunQuery.bindValue(1, 1);
  insertRunQuery.bindValue(2, static_cast<int>(dedup::MediaMode::Both));
  if (!insertRunQuery.exec())
  {
    setSqlError(insertRunQuery, errorMessage);
    db.rollback();
    return false;
  }
  const qint64 recoveryRunId = insertRunQuery.lastInsertId().toLongLong();

  const auto updateRecoverableRows = [&](const QString& whereClause) {
    QSqlQuery updateFilesQuery(db);
    const QString updateSql = QStringLiteral("UPDATE files SET last_seen_run = ? WHERE ")
                              + validRecoverableFileWhereClause() + QStringLiteral(" AND ")
                              + whereClause;
    if (!updateFilesQuery.prepare(updateSql))
    {
      setSqlError(updateFilesQuery, errorMessage);
      return false;
    }
    updateFilesQuery.bindValue(0, recoveryRunId);
    if (!updateFilesQuery.exec())
    {
      setSqlError(updateFilesQuery, errorMessage);
      return false;
    }
    return true;
  };

  if (
    (hasUnfinishedRuns && !updateRecoverableRows(unfinishedNonPartialRunWhereClause()))
    || (hasMissingRuns && !updateRecoverableRows(missingRunWhereClause())))
  {
    db.rollback();
    return false;
  }

  if (!db.commit())
  {
    setDatabaseError(db, errorMessage);
    db.rollback();
    return false;
  }

  reportStats();
  return true;
}

QString resultsRevisionTableSql()
{
  // The revision is a random token, not a counter: a WAL tail lost on power
  // failure must never let an already stamped value come back for new content.
  return QStringLiteral(
    "CREATE TABLE results_revision("
    "id INTEGER PRIMARY KEY CHECK(id=1),"
    "lineage BLOB NOT NULL CHECK(typeof(lineage)='blob' AND length(lineage)=16),"
    "revision INTEGER NOT NULL)");
}

// Optional and unverified: without it the Recycle Bin prune logs nothing and
// every persisted summary simply rebuilds. end_revision NULL = never finished;
// group_keys NULL = unknown or too many keys.
QString resultsRevisionLogTableSql()
{
  return QStringLiteral(
    "CREATE TABLE IF NOT EXISTS results_revision_log("
    "seq INTEGER PRIMARY KEY,"
    "base_revision INTEGER NOT NULL,"
    "end_revision INTEGER,"
    "group_keys TEXT)");
}

struct ResultsRevisionTrigger final
{
  QString name;
  QString table;
  // The same trigger on the other publication table; empty for the others.
  QString twinName;
  QString sql;
};

// Every write the duplicate-group aggregate can observe replaces the token.
// No name may contain "files": normalizePublicationDefinition() rewrites it.
const QVector<ResultsRevisionTrigger>& resultsRevisionTriggers()
{
  static const QVector<ResultsRevisionTrigger> triggers = [] {
    QVector<ResultsRevisionTrigger> list;
    const auto add = [&list](
                       const QString& name,
                       const QString& table,
                       const QString& event,
                       const QString& twinName = {}) {
      list.push_back(
        {name,
         table,
         twinName,
         QStringLiteral(
           "CREATE TRIGGER %1 AFTER %2 "
           "BEGIN UPDATE results_revision SET revision=random() WHERE id=1; END")
           .arg(name, event.arg(table))});
    };
    // The publication swap renames files and scan_publish_files into each
    // other, so both tables carry the trio and each keeps a complete set.
    const QVector<QPair<QString, QString>> publicationEvents{
      {QStringLiteral("insert"), QStringLiteral("INSERT ON %1")},
      {QStringLiteral("delete"), QStringLiteral("DELETE ON %1")},
      {QStringLiteral("update"),
       QStringLiteral(
         "UPDATE OF file_id,dir_id,leaf_name,hash,size_bytes,media_type,width,height,"
         "created_ms,modified_ms,accessed_ms,last_seen_run,discovery_session_id ON %1")}};
    for (const auto& [suffix, event] : publicationEvents)
    {
      const QString liveName = QStringLiteral("trg_results_revision_live_") + suffix;
      const QString publishName = QStringLiteral("trg_results_revision_publish_") + suffix;
      add(liveName, QStringLiteral("files"), event, publishName);
      add(publishName, QStringLiteral("scan_publish_files"), event, liveName);
    }
    // The aggregate reads finished runs, open coverage and unresolved findings.
    add(
      QStringLiteral("trg_results_revision_run_insert"),
      QStringLiteral("scan_runs"),
      QStringLiteral("INSERT ON %1"));
    add(
      QStringLiteral("trg_results_revision_run_delete"),
      QStringLiteral("scan_runs"),
      QStringLiteral("DELETE ON %1 WHEN OLD.finished_ms>0"));
    add(
      QStringLiteral("trg_results_revision_run_update"),
      QStringLiteral("scan_runs"),
      QStringLiteral(
        "UPDATE OF id,finished_ms,is_partial ON %1 "
        "WHEN OLD.id IS NOT NEW.id OR OLD.finished_ms IS NOT NEW.finished_ms "
        "OR OLD.is_partial IS NOT NEW.is_partial"));
    add(
      QStringLiteral("trg_results_revision_session_insert"),
      QStringLiteral("scan_discovery_sessions"),
      QStringLiteral("INSERT ON %1"));
    add(
      QStringLiteral("trg_results_revision_session_delete"),
      QStringLiteral("scan_discovery_sessions"),
      QStringLiteral("DELETE ON %1 WHEN OLD.coverage_state=0"));
    add(
      QStringLiteral("trg_results_revision_session_update"),
      QStringLiteral("scan_discovery_sessions"),
      QStringLiteral(
        "UPDATE OF id,coverage_state ON %1 "
        "WHEN OLD.id IS NOT NEW.id OR OLD.coverage_state IS NOT NEW.coverage_state"));
    add(
      QStringLiteral("trg_results_revision_finding_insert"),
      QStringLiteral("cache_validation_findings"),
      QStringLiteral("INSERT ON %1"));
    add(
      QStringLiteral("trg_results_revision_finding_delete"),
      QStringLiteral("cache_validation_findings"),
      QStringLiteral("DELETE ON %1 WHEN OLD.resolved_ms IS NULL"));
    add(
      QStringLiteral("trg_results_revision_finding_update"),
      QStringLiteral("cache_validation_findings"),
      QStringLiteral(
        "UPDATE OF path_key,path,resolved_ms ON %1 "
        "WHEN OLD.path_key IS NOT NEW.path_key "
        "OR OLD.path IS NOT NEW.path "
        "OR (OLD.resolved_ms IS NULL) IS NOT (NEW.resolved_ms IS NULL)"));
    return list;
  }();
  return triggers;
}

// Never fatal: on any failure the feature stays off and the cache opens as before.
void ensureResultsRevisionObjects(QSqlDatabase& db)
{
  {
    // Outside the state check so existing caches gain it without a repair.
    QSqlQuery logTable(db);
    if (!logTable.exec(resultsRevisionLogTableSql()))
    {
      qWarning(
        "Results revision log was not ensured: %s", qUtf8Printable(logTable.lastError().text()));
    }
  }
  if (readResultsRevisionState(db))
  {
    return;
  }
  QString error;
  const auto execute = [&db, &error](const QString& sql) {
    QSqlQuery query(db);
    if (query.exec(sql))
    {
      return true;
    }
    error = query.lastError().text();
    return false;
  };
  if (!execute(QStringLiteral("BEGIN IMMEDIATE")))
  {
    qWarning("Results revision objects were not ensured: %s", qUtf8Printable(error));
    return;
  }
  const auto repair = [&]() {
    // Another connection may have repaired them while this one waited for the lock.
    if (readResultsRevisionState(db))
    {
      return true;
    }
    QStringList names;
    for (const ResultsRevisionTrigger& trigger : resultsRevisionTriggers())
    {
      names.push_back(trigger.name);
    }
    {
      QSqlQuery foreign(db);
      if (!foreign.exec(QStringLiteral(
            "SELECT name FROM main.sqlite_schema "
            "WHERE type='trigger' AND instr(lower(sql),'results_revision')>0")))
      {
        error = foreign.lastError().text();
        return false;
      }
      while (foreign.next())
      {
        names.push_back(foreign.value(0).toString());
      }
    }
    names.removeDuplicates();
    for (QString name : names)
    {
      name.replace(QLatin1Char('"'), QStringLiteral("\"\""));
      if (!execute(QStringLiteral("DROP TRIGGER IF EXISTS main.\"%1\"").arg(name)))
      {
        return false;
      }
    }
    // Triggers are dropped before the table and created after it, in one
    // transaction, so no write can ever meet a trigger whose table is missing.
    if (
      !execute(QStringLiteral("DROP TABLE IF EXISTS main.results_revision"))
      || !execute(resultsRevisionTableSql())
      || !execute(resultsRevisionLogTableSql())
      || !execute(QStringLiteral(
        "INSERT INTO results_revision(id,lineage,revision) VALUES(1,randomblob(16),random())")))
    {
      return false;
    }
    for (const ResultsRevisionTrigger& trigger : resultsRevisionTriggers())
    {
      if (!execute(trigger.sql))
      {
        return false;
      }
    }
    if (!readResultsRevisionState(db))
    {
      error = QStringLiteral("The recreated objects did not verify.");
      return false;
    }
    return true;
  };
  if (repair() && execute(QStringLiteral("COMMIT")))
  {
    return;
  }
  static_cast<void>(db.rollback());
  qWarning("Results revision objects were not ensured: %s", qUtf8Printable(error));
}

}  // namespace

#ifdef FS_DEDUP_TESTING_STORAGE_RESERVE
void setStartupRecoveryTestObserverForTesting(StartupRecoveryTestObserver observer)
{
  g_startupRecoveryTestObserver = std::move(observer);
}
#endif

bool ensureScanPublishFileIndexes(QSqlDatabase& db, QString* errorMessage)
{
  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return false;
  }

  // A crash can leave the previous canonical image in scan_publish_files
  // after the publication table swap but before its bounded post-commit
  // drain.  Do not build a second full index family over that potentially
  // multi-gigabyte image during startup; the post-commit drain (or the next
  // maintenance pass) will call this helper again once it is empty.
  QSqlQuery pendingRows(db);
  if (!pendingRows.exec(QStringLiteral(
        "SELECT 1 FROM scan_publish_files LIMIT 1")))
  {
    setSqlError(pendingRows, errorMessage);
    return false;
  }
  if (pendingRows.next())
  {
    return true;
  }
  return executeSchemaIndexStatements(db, scanPublishIndexStatements(), errorMessage);
}

QString activePublicationIndexName(
  const QSqlDatabase& db, const QString& canonicalIndexName, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return {};
  }

  const QStringList& canonicalIndexes = canonicalPublicationIndexNames();
  const QStringList& stagingIndexes = scanPublishIndexNames();
  const qsizetype index = canonicalIndexes.indexOf(canonicalIndexName);
  if (index < 0 || index >= stagingIndexes.size())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Unknown publication index '%1'.").arg(canonicalIndexName);
    }
    return {};
  }

  QString canonicalOwner;
  QString stagingOwner;
  bool canonicalPresent = false;
  bool stagingPresent = false;
  if (
    !publicationIndexOwner(
      db,
      canonicalIndexName,
      &canonicalOwner,
      &canonicalPresent,
      errorMessage)
    || !publicationIndexOwner(
      db,
      stagingIndexes.at(index),
      &stagingOwner,
      &stagingPresent,
      errorMessage))
  {
    return {};
  }

  const bool canonicalOnFiles = canonicalPresent && canonicalOwner == QStringLiteral("files");
  const bool canonicalOnStaging =
    canonicalPresent && canonicalOwner == QStringLiteral("scan_publish_files");
  const bool stagingOnFiles = stagingPresent && stagingOwner == QStringLiteral("files");
  const bool stagingOnStaging =
    stagingPresent && stagingOwner == QStringLiteral("scan_publish_files");
  if (canonicalOnFiles && stagingOnStaging)
  {
    return canonicalIndexName;
  }
  if (stagingOnFiles && canonicalOnStaging)
  {
    return stagingIndexes.at(index);
  }

  if (errorMessage != nullptr)
  {
    *errorMessage = QStringLiteral(
                      "Publication index pair '%1'/'%2' is not split between files and "
                      "scan_publish_files.")
                      .arg(canonicalIndexName, stagingIndexes.at(index));
  }
  return {};
}

bool validateCurrentStorageLayout(QSqlDatabase& db, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  bool valid = false;
  if (!currentStorageLayoutIsValid(db, &valid, errorMessage))
  {
    return false;
  }
  if (!valid && errorMessage != nullptr && errorMessage->isEmpty())
  {
    *errorMessage = QStringLiteral("The database does not satisfy the complete storage contract.");
  }
  return valid;
}

std::optional<ResultsRevisionState> readResultsRevisionState(const QSqlDatabase& db)
{
  if (!db.isOpen())
  {
    return std::nullopt;
  }
  {
    QSqlQuery table(db);
    if (
      !table.exec(QStringLiteral(
        "SELECT sql FROM main.sqlite_schema WHERE type='table' AND name='results_revision'"))
      || !table.next()
      || normalizeSchemaDefinition(table.value(0).toString())
           != normalizeSchemaDefinition(resultsRevisionTableSql()))
    {
      return std::nullopt;
    }
  }

  QHash<QString, SchemaObjectLayout> triggers;
  {
    QSqlQuery query(db);
    if (!query.exec(QStringLiteral(
          "SELECT name,tbl_name,sql FROM main.sqlite_schema "
          "WHERE type='trigger' AND instr(lower(sql),'results_revision')>0")))
    {
      return std::nullopt;
    }
    while (query.next())
    {
      triggers.insert(
        query.value(0).toString(),
        SchemaObjectLayout{query.value(1).toString(), query.value(2).toString(), true});
    }
  }
  const QVector<ResultsRevisionTrigger>& expected = resultsRevisionTriggers();
  // An extra trigger writing the token could make an unchanged token lie.
  if (triggers.size() != expected.size())
  {
    return std::nullopt;
  }
  const auto isPublicationTable = [](const QString& owner) {
    return owner == QStringLiteral("files") || owner == QStringLiteral("scan_publish_files");
  };
  for (const ResultsRevisionTrigger& trigger : expected)
  {
    const auto found = triggers.constFind(trigger.name);
    if (found == triggers.cend())
    {
      return std::nullopt;
    }
    if (trigger.twinName.isEmpty())
    {
      if (
        found->owner != trigger.table
        || normalizeSchemaDefinition(found->sql) != normalizeSchemaDefinition(trigger.sql))
      {
        return std::nullopt;
      }
      continue;
    }
    // Either swap orientation is valid, but each table must own one twin.
    const auto twin = triggers.constFind(trigger.twinName);
    const auto normalize = [&trigger](const QString& sql) {
      return normalizePublicationDefinition(
        sql,
        QStringLiteral("files"),
        QStringLiteral("scan_publish_files"),
        trigger.name,
        trigger.twinName);
    };
    if (
      twin == triggers.cend() || !isPublicationTable(found->owner)
      || !isPublicationTable(twin->owner) || found->owner == twin->owner
      || normalize(found->sql) != normalize(trigger.sql))
    {
      return std::nullopt;
    }
  }

  QSqlQuery row(db);
  if (
    !row.exec(QStringLiteral(
      "SELECT lineage,revision FROM main.results_revision WHERE id=1 "
      "AND typeof(lineage)='blob' AND length(lineage)=16 AND typeof(revision)='integer'"))
    || !row.next())
  {
    return std::nullopt;
  }
  return ResultsRevisionState{row.value(0).toByteArray(), row.value(1).toLongLong()};
}

bool enableAndVerifyForeignKeys(QSqlDatabase& db, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return false;
  }

  QSqlQuery enable(db);
  if (!enable.exec(QStringLiteral("PRAGMA foreign_keys = ON")))
  {
    setSqlError(enable, errorMessage);
    if (errorMessage != nullptr && errorMessage->isEmpty())
    {
      *errorMessage = QStringLiteral("Failed to enable SQLite foreign-key enforcement.");
    }
    return false;
  }
  enable.finish();

  QSqlQuery verify(db);
  if (!verify.exec(QStringLiteral("PRAGMA foreign_keys")) || !verify.next())
  {
    setSqlError(verify, errorMessage);
    if (errorMessage != nullptr && errorMessage->isEmpty())
    {
      *errorMessage = QStringLiteral("Failed to verify SQLite foreign-key enforcement.");
    }
    return false;
  }
  if (verify.value(0).toInt() != 1)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite refused foreign-key enforcement.");
    }
    return false;
  }
  return true;
}

const QVector<ProductionQueryIndexManifestEntry>& productionQueryIndexManifest()
{
  // These are deliberately literal, read-only EXPLAIN shapes.  They contain
  // no user paths or file content and are suitable for both schema tests and
  // a future opt-in cache-health diagnostic.  The predicates mirror the
  // partial-index predicates, so SQLite cannot silently fall back to a full
  // table scan while a required index is being reviewed.
  static const QVector<ProductionQueryIndexManifestEntry> manifest{
    {QStringLiteral("canonical_path_lookup"),
     QStringLiteral("idx_files_dir_leaf_unique"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT files.file_id FROM file_directories AS dir "
       "INDEXED BY idx_file_directories_dir_key "
       "JOIN files INDEXED BY idx_files_dir_leaf_unique ON files.dir_id=dir.dir_id "
       "WHERE dir.dir_key=X'00' AND files.leaf_name='a' LIMIT 1"),
     QStringLiteral("idx_scan_publish_dir_leaf_unique")},
    {QStringLiteral("validation_untracked_keyset"),
     QStringLiteral("idx_files_dir_leaf_unique"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT files.file_id FROM file_directories AS dir "
       "INDEXED BY idx_file_directories_dir_key "
       "JOIN files INDEXED BY idx_files_dir_leaf_unique ON files.dir_id=dir.dir_id "
       "WHERE files.leaf_name<>'' ORDER BY dir.dir_key,files.leaf_name LIMIT 1"),
     QStringLiteral("idx_scan_publish_dir_leaf_unique")},
    {QStringLiteral("validation_unverified_age"),
     QStringLiteral("idx_files_validation_unverified"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT file_id FROM files "
       "INDEXED BY idx_files_validation_unverified "
       "WHERE last_successful_ms=0 AND volume_serial<>0 "
       "ORDER BY volume_serial,last_attempt_ms,first_indexed_ms,file_id LIMIT 1"),
     QStringLiteral("idx_scan_publish_validation_unverified")},
    {QStringLiteral("validation_verified_age"),
     QStringLiteral("idx_files_validation_verified"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT file_id FROM files "
       "INDEXED BY idx_files_validation_verified "
       "WHERE last_successful_ms>0 AND volume_serial<>0 "
       "ORDER BY volume_serial,last_successful_ms,first_indexed_ms,file_id LIMIT 1"),
     QStringLiteral("idx_scan_publish_validation_verified")},
    {QStringLiteral("invalid_cache_cleanup"),
     QStringLiteral("idx_files_invalid_cache_rows"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT file_id FROM files INDEXED BY idx_files_invalid_cache_rows "
       "WHERE length(hash)<>32 LIMIT 1"),
     QStringLiteral("idx_scan_publish_invalid_cache_rows")},
    {QStringLiteral("duplicate_group_load"),
     QStringLiteral("idx_files_group_active"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT file_id "
       "FROM files INDEXED BY idx_files_group_active "
       "WHERE media_type=1 AND typeof(hash)='blob' AND length(hash)=32 "
       "AND dir_id>0 AND leaf_name<>'' LIMIT 1"),
     QStringLiteral("idx_scan_publish_group_active")},
    {QStringLiteral("duplicate_file_path_load"),
     QStringLiteral("idx_files_group_active"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT dir.dir_path || files.leaf_name "
       "FROM files INDEXED BY idx_files_group_active "
       "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
       "WHERE files.media_type=1 AND files.hash="
       "X'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' "
       "AND typeof(files.hash)='blob' AND length(files.hash)=32 "
       "AND files.size_bytes=1 AND files.width=-1 AND files.height=-1 "
       "AND files.dir_id>0 AND files.leaf_name<>'' "
       "ORDER BY dir.dir_path || files.leaf_name LIMIT 1"),
     QStringLiteral("idx_scan_publish_group_active")},
    // The exact statement startup runs, unhinted: the planner has to find the index itself.
    {QStringLiteral("startup_missing_run_preflight"),
     QStringLiteral("idx_files_seen"),
     QStringLiteral("EXPLAIN QUERY PLAN ") + missingRunPreflightSql(),
     QStringLiteral("idx_scan_publish_seen")}};
  return manifest;
}

bool validateDatabaseSchemaVersion(QSqlDatabase& db, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return false;
  }
  // Any readable version is accepted here: a non-baseline version is routed
  // to the confirmed clean reset by ensureDatabaseSchema(), not rejected.
  return readDatabaseSchemaVersion(db, errorMessage) >= 0;
}

bool databaseSchemaRequiresCleanReset(
  QSqlDatabase& db, int* sourceSchemaVersion, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return false;
  }
  const int schemaVersion = readDatabaseSchemaVersion(db, errorMessage);
  if (sourceSchemaVersion != nullptr)
  {
    *sourceSchemaVersion = schemaVersion;
  }
  if (schemaVersion < 0)
  {
    return false;
  }
  if (schemaVersion == 0)
  {
    return false;  // empty database: initialized as the baseline
  }
  if (schemaVersion == 1)
  {
    V1StorageLayoutInspection v1Layout;
    if (!inspectV1StorageLayout(db, &v1Layout, errorMessage))
    {
      return false;
    }
    return !v1Layout.valid;
  }
  if (schemaVersion != kCurrentDatabaseSchemaVersion)
  {
    return true;
  }
  bool layoutValid = false;
  if (!currentStorageLayoutIsValid(db, &layoutValid, errorMessage))
  {
    return false;
  }
  return !layoutValid;
}

bool initializeEmptyDatabaseSchema(QSqlDatabase& db, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  const int schemaVersion = readDatabaseSchemaVersion(db, errorMessage);
  if (schemaVersion < 0)
  {
    return false;
  }
  if (schemaVersion != 0)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The replacement database must be empty and uninitialized.");
    }
    return false;
  }
  SchemaMaintenanceStatus status;
  if (!ensureDatabaseSchema(db, errorMessage, &status))
  {
    return false;
  }
  return !status.cleanResetRequired
         && readDatabaseSchemaVersion(db, errorMessage) == kCurrentDatabaseSchemaVersion;
}

bool ensureDatabaseSchema(
  QSqlDatabase& db,
  QString* errorMessage,
  SchemaMaintenanceStatus* maintenanceStatus,
  const std::atomic_bool* cancelToken)
{
  auto cancellationRequested = [&]() { return cancelToken != nullptr && cancelToken->load(); };
  auto cancelSchema = [&]() -> bool {
    if (errorMessage != nullptr)
    {
      errorMessage->clear();
    }
    return false;
  };

  if (maintenanceStatus != nullptr)
  {
    *maintenanceStatus = {};
  }

  if (!db.isOpen())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("SQLite database is not open.");
    }
    return false;
  }

  auto execSql = [&](const QString& sql) -> bool {
    QSqlQuery query(db);
    if (query.exec(sql))
    {
      return true;
    }

    if (errorMessage != nullptr)
    {
      *errorMessage = query.lastError().text();
    }
    return false;
  };

  const int schemaVersion = readDatabaseSchemaVersion(db, errorMessage);
  if (schemaVersion < 0)
  {
    return false;
  }
  if (maintenanceStatus != nullptr)
  {
    maintenanceStatus->sourceSchemaVersion = schemaVersion;
  }

  // Only empty (v0), valid v1 (migrated atomically to v2), and valid v2
  // databases are ever opened in place.  Any other non-zero version, and any
  // v1/v2 database whose physical layout does not satisfy the strict storage
  // contract, is reported for the explicit clean-reset flow before this
  // function issues a single mutating statement.  That is a promise about this
  // function only: the writer negotiates WAL before calling it, and startup
  // Trash recovery may still create its journal tables, both by design.
  if (schemaVersion != 0 && schemaVersion != 1 && schemaVersion != kCurrentDatabaseSchemaVersion)
  {
    if (maintenanceStatus != nullptr)
    {
      maintenanceStatus->cleanResetRequired = true;
    }
    return true;
  }
  if (schemaVersion == 1)
  {
    V1StorageLayoutInspection v1Layout;
    if (!inspectV1StorageLayout(db, &v1Layout, errorMessage))
    {
      return false;
    }
    if (!v1Layout.valid)
    {
      if (maintenanceStatus != nullptr)
      {
        maintenanceStatus->cleanResetRequired = true;
      }
      return true;
    }
    if (cancellationRequested())
    {
      return cancelSchema();
    }
    if (!migrateSchemaV1ToV2(db, v1Layout, errorMessage, cancelToken))
    {
      return false;
    }
  }
  else if (schemaVersion == kCurrentDatabaseSchemaVersion)
  {
    bool layoutValid = false;
    if (!currentStorageLayoutIsValid(db, &layoutValid, errorMessage))
    {
      return false;
    }
    if (!layoutValid)
    {
      if (maintenanceStatus != nullptr)
      {
        maintenanceStatus->cleanResetRequired = true;
      }
      return true;
    }
  }

  // auto_vacuum must be selected before the first user table is created.  Do
  // this only for an uninitialized database: SQLite intentionally ignores the
  // assignment once tables exist.
  if (schemaVersion == 0 && !execSql(QStringLiteral("PRAGMA auto_vacuum = INCREMENTAL")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_runs ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "started_ms INTEGER NOT NULL,"
        "finished_ms INTEGER NOT NULL DEFAULT 0,"
        "media_mode INTEGER NOT NULL,"
        "is_partial INTEGER NOT NULL DEFAULT 0 CHECK(is_partial IN (0, 1))"
        ")")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_volume_journals ("
        "volume_key TEXT NOT NULL,"
        "scope_set_key TEXT NOT NULL,"
        "volume_serial INTEGER NOT NULL DEFAULT 0,"
        "journal_id BLOB NOT NULL,"
        "next_usn INTEGER NOT NULL,"
        "completed_run INTEGER NOT NULL,"
        "updated_ms INTEGER NOT NULL,"
        "PRIMARY KEY(volume_key, scope_set_key),"
        "FOREIGN KEY(completed_run) REFERENCES scan_runs(id) ON DELETE CASCADE"
        ")")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS file_directories ("
        "dir_id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "dir_path TEXT NOT NULL CHECK(dir_path <> ''),"
        "dir_key BLOB NOT NULL CHECK(typeof(dir_key) = 'blob' AND length(dir_key) > 0)"
        ")"))
      || !execSql(QStringLiteral(
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_file_directories_dir_key "
        "ON file_directories(dir_key)")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS files ("
        "file_id INTEGER PRIMARY KEY,"
        "dir_id INTEGER NOT NULL DEFAULT 0,"
        "leaf_name TEXT NOT NULL,"
        "hash BLOB NOT NULL CHECK(typeof(hash) = 'blob' AND length(hash) IN (0, 32)),"
        "size_bytes INTEGER NOT NULL,"
        "media_type INTEGER NOT NULL,"
        "width INTEGER NOT NULL DEFAULT -1,"
        "height INTEGER NOT NULL DEFAULT -1,"
        "created_ms INTEGER NOT NULL DEFAULT 0,"
        "modified_ms INTEGER NOT NULL DEFAULT 0,"
        "accessed_ms INTEGER NOT NULL DEFAULT 0,"
        "volume_serial INTEGER NOT NULL DEFAULT 0,"
        "physical_file_id BLOB NOT NULL DEFAULT X'' "
        "CHECK(typeof(physical_file_id) = 'blob' AND length(physical_file_id) IN (0, 16)),"
        "change_time_100ns INTEGER NOT NULL DEFAULT 0,"
        "link_count INTEGER NOT NULL DEFAULT 0,"
        "reparse_tag INTEGER NOT NULL DEFAULT 0,"
        "attributes INTEGER NOT NULL DEFAULT 0,"
        "last_seen_run INTEGER NOT NULL DEFAULT 0,"
        "discovery_session_id INTEGER NOT NULL DEFAULT 0,"
        "first_indexed_ms INTEGER NOT NULL DEFAULT 0 CHECK(first_indexed_ms >= 0),"
        "last_attempt_ms INTEGER NOT NULL DEFAULT 0 CHECK(last_attempt_ms >= 0),"
        "last_successful_ms INTEGER NOT NULL DEFAULT 0 CHECK(last_successful_ms >= 0),"
        "last_manual_run_id INTEGER NOT NULL DEFAULT 0 CHECK(last_manual_run_id >= 0)"
        ")")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_publish_files ("
        "file_id INTEGER PRIMARY KEY,"
        "dir_id INTEGER NOT NULL DEFAULT 0,"
        "leaf_name TEXT NOT NULL,"
        "hash BLOB NOT NULL CHECK(typeof(hash) = 'blob' AND length(hash) IN (0, 32)),"
        "size_bytes INTEGER NOT NULL,"
        "media_type INTEGER NOT NULL,"
        "width INTEGER NOT NULL DEFAULT -1,"
        "height INTEGER NOT NULL DEFAULT -1,"
        "created_ms INTEGER NOT NULL DEFAULT 0,"
        "modified_ms INTEGER NOT NULL DEFAULT 0,"
        "accessed_ms INTEGER NOT NULL DEFAULT 0,"
        "volume_serial INTEGER NOT NULL DEFAULT 0,"
        "physical_file_id BLOB NOT NULL DEFAULT X'' "
        "CHECK(typeof(physical_file_id) = 'blob' AND length(physical_file_id) IN (0, 16)),"
        "change_time_100ns INTEGER NOT NULL DEFAULT 0,"
        "link_count INTEGER NOT NULL DEFAULT 0,"
        "reparse_tag INTEGER NOT NULL DEFAULT 0,"
        "attributes INTEGER NOT NULL DEFAULT 0,"
        "last_seen_run INTEGER NOT NULL DEFAULT 0,"
        "discovery_session_id INTEGER NOT NULL DEFAULT 0,"
        "first_indexed_ms INTEGER NOT NULL DEFAULT 0 CHECK(first_indexed_ms >= 0),"
        "last_attempt_ms INTEGER NOT NULL DEFAULT 0 CHECK(last_attempt_ms >= 0),"
        "last_successful_ms INTEGER NOT NULL DEFAULT 0 CHECK(last_successful_ms >= 0),"
        "last_manual_run_id INTEGER NOT NULL DEFAULT 0 CHECK(last_manual_run_id >= 0)"
        ")")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_stage_files ("
        "dir_id INTEGER NOT NULL,"
        "leaf_name TEXT NOT NULL,"
        "hash BLOB NOT NULL CHECK(typeof(hash) = 'blob' AND length(hash) IN (0, 32)),"
        "size_bytes INTEGER NOT NULL,"
        "media_type INTEGER NOT NULL,"
        "width INTEGER NOT NULL DEFAULT -1,"
        "height INTEGER NOT NULL DEFAULT -1,"
        "created_ms INTEGER NOT NULL DEFAULT 0,"
        "modified_ms INTEGER NOT NULL DEFAULT 0,"
        "accessed_ms INTEGER NOT NULL DEFAULT 0,"
        "volume_serial INTEGER NOT NULL DEFAULT 0,"
        "physical_file_id BLOB NOT NULL DEFAULT X'' "
        "CHECK(typeof(physical_file_id) = 'blob' AND length(physical_file_id) IN (0, 16)),"
        "change_time_100ns INTEGER NOT NULL DEFAULT 0,"
        "link_count INTEGER NOT NULL DEFAULT 0,"
        "reparse_tag INTEGER NOT NULL DEFAULT 0,"
        "attributes INTEGER NOT NULL DEFAULT 0,"
        "last_seen_run INTEGER NOT NULL,"
        "skip_reason INTEGER NOT NULL DEFAULT 0,"
        "cloud_verified INTEGER NOT NULL DEFAULT 0 CHECK(cloud_verified IN(0,1)),"
        "discovery_session_id INTEGER NOT NULL DEFAULT 0,"
        "PRIMARY KEY(last_seen_run, dir_id, leaf_name),"
        "FOREIGN KEY(last_seen_run) REFERENCES scan_runs(id) ON DELETE CASCADE"
        ")")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_sessions ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "configuration_digest BLOB NOT NULL "
        "CHECK(typeof(configuration_digest) = 'blob' AND length(configuration_digest) = 32),"
        "generation INTEGER NOT NULL CHECK(generation > 0),"
        "state INTEGER NOT NULL CHECK(state BETWEEN 0 AND 6),"
        "coverage_state INTEGER NOT NULL DEFAULT 0 CHECK(coverage_state IN (0, 1)),"
        "media_mode INTEGER NOT NULL CHECK(media_mode BETWEEN 0 AND 2),"
        "authorization_epoch INTEGER NOT NULL DEFAULT 0 CHECK(authorization_epoch >= 0),"
        "created_ms INTEGER NOT NULL,"
        "updated_ms INTEGER NOT NULL,"
        "completed_ms INTEGER,"
        "error TEXT NOT NULL DEFAULT '',"
        // These fields are a compact, durable membership/count snapshot for
        // the discovery plan.  They are intentionally separate from the
        // session phase: validation may still be draining file rows after
        // the directory/journal frontier has already closed.
        "discovered_candidates INTEGER NOT NULL DEFAULT 0 "
        "CHECK(discovered_candidates >= 0),"
        "candidate_plan_state INTEGER NOT NULL DEFAULT 0 "
        "CHECK(candidate_plan_state BETWEEN 0 AND 2),"
        "candidate_count_valid INTEGER NOT NULL DEFAULT 1 "
        "CHECK(candidate_count_valid IN (0, 1)),"
        // This counter is exact only while the membership check marker is
        // maintained; an invalidated session stays unknown rather than
        // fabricating a value from prunable frontier rows.
        "unique_checked_count INTEGER NOT NULL DEFAULT 0 "
        "CHECK(unique_checked_count >= 0),"
        "unique_checked_count_valid INTEGER NOT NULL DEFAULT 0 "
        "CHECK(unique_checked_count_valid IN (0, 1)),"
        "CHECK(completed_ms IS NULL OR completed_ms >= created_ms),"
        "CHECK(coverage_state = 0 OR state = 5)"
        ")")))
  {
    return false;
  }

  // Superseded frontier reclamation is resumable independently of the
  // session's human-readable error/provenance.  The phase identifies the
  // current child table and the typed key stores the last committed deletion
  // boundary, so a crash can only repeat an already-idempotent bounded page.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_gc_cursor ("
        "session_id INTEGER PRIMARY KEY,"
        "phase INTEGER NOT NULL CHECK(phase BETWEEN 0 AND 10),"
        "table_name TEXT NOT NULL CHECK(table_name <> ''),"
        "cursor_kind INTEGER NOT NULL DEFAULT 0 CHECK(cursor_kind IN (0,1)),"
        "last_numeric_key INTEGER NOT NULL DEFAULT 0 CHECK(last_numeric_key >= 0),"
        "last_blob_key BLOB NOT NULL DEFAULT X'' CHECK(typeof(last_blob_key)='blob'),"
        "updated_ms INTEGER NOT NULL CHECK(updated_ms >= 0),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  // A normalized-prefix + leaf-digest ledger is deliberately independent of
  // active frontier rows: promotion and completed-frontier pruning may remove
  // those rows, but the snapshot must not count a candidate twice or lose it
  // before the plan is closed.  Configuration changes explicitly invalidate
  // the ledger in DurableScanState before a new plan is admitted.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_membership_prefixes ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "session_id INTEGER NOT NULL,"
        "dir_key TEXT NOT NULL COLLATE BINARY,"
        "UNIQUE(session_id, dir_key),"
        "UNIQUE(session_id, id),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE"
        ")")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_candidate_membership ("
        "session_id INTEGER NOT NULL,"
        "prefix_id INTEGER NOT NULL,"
        "leaf_hash BLOB NOT NULL CHECK(typeof(leaf_hash) = 'blob' AND length(leaf_hash) = 16),"
        // Membership rows are retained after a plan is superseded so starting
        // a new multi-million-file traversal never needs an unbounded DELETE.
        // Generation zero means the row was admitted without a known plan
        // generation; such rows are never counted toward a current plan.
        "plan_generation INTEGER NOT NULL DEFAULT 0 CHECK(plan_generation >= 0),"
        // Zero means this path has not reached a durable validation boundary
        // for its current plan generation. Keeping the marker with the
        // membership row avoids a second million-row ledger.
        "checked_generation INTEGER NOT NULL DEFAULT 0 CHECK(checked_generation >= 0),"
        "PRIMARY KEY(session_id, prefix_id, leaf_hash),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE,"
        "FOREIGN KEY(session_id, prefix_id) "
        "REFERENCES scan_discovery_membership_prefixes(session_id, id) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_scopes ("
        "session_id INTEGER NOT NULL,"
        "scope_kind INTEGER NOT NULL CHECK(scope_kind IN (0, 1)),"
        "ordinal INTEGER NOT NULL CHECK(ordinal >= 0),"
        "locator TEXT NOT NULL CHECK(locator <> ''),"
        "path_key BLOB NOT NULL CHECK(typeof(path_key) = 'blob' AND length(path_key) > 0),"
        "root_volume_serial BLOB NOT NULL "
        "CHECK(typeof(root_volume_serial) = 'blob' AND length(root_volume_serial) = 8),"
        "root_file_id BLOB NOT NULL "
        "CHECK(typeof(root_file_id) = 'blob' AND length(root_file_id) = 16),"
        "volume_key BLOB NOT NULL "
        "CHECK(typeof(volume_key) = 'blob' AND length(volume_key) > 0),"
        "enabled INTEGER NOT NULL DEFAULT 1 CHECK(enabled IN (0, 1)),"
        "PRIMARY KEY(session_id, scope_kind, ordinal),"
        "UNIQUE(session_id, scope_kind, path_key),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_volumes ("
        "session_id INTEGER NOT NULL,"
        "volume_key BLOB NOT NULL "
        "CHECK(typeof(volume_key) = 'blob' AND length(volume_key) > 0),"
        "volume_serial BLOB NOT NULL "
        "CHECK(typeof(volume_serial) = 'blob' AND length(volume_serial) = 8),"
        "journal_supported INTEGER NOT NULL CHECK(journal_supported IN (0, 1)),"
        "journal_id BLOB,"
        "baseline_usn INTEGER NOT NULL DEFAULT 0 CHECK(baseline_usn >= 0),"
        "cursor_usn INTEGER NOT NULL DEFAULT 0 CHECK(cursor_usn >= 0),"
        "fence_usn INTEGER NOT NULL DEFAULT 0 CHECK(fence_usn >= 0),"
        "state INTEGER NOT NULL DEFAULT 0 CHECK(state BETWEEN 0 AND 3),"
        "error TEXT NOT NULL DEFAULT '',"
        "PRIMARY KEY(session_id, volume_key),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE,"
        "CHECK(journal_supported = 1 OR journal_id IS NULL),"
        "CHECK(cursor_usn >= baseline_usn),"
        "CHECK(fence_usn = 0 OR fence_usn >= cursor_usn)"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  // Slow-volume admission barriers retain the deferred frontier across
  // cancellation, crashes, and restarts.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_volume_deferrals ("
        "session_id INTEGER NOT NULL,"
        "volume_key BLOB NOT NULL "
        "CHECK(typeof(volume_key) = 'blob' AND length(volume_key) > 0),"
        "reason TEXT NOT NULL CHECK(reason <> ''),"
        "is_deferred INTEGER NOT NULL DEFAULT 1 CHECK(is_deferred IN (0, 1)),"
        "deferred_ms INTEGER NOT NULL CHECK(deferred_ms >= 0),"
        "updated_ms INTEGER NOT NULL CHECK(updated_ms >= deferred_ms),"
        "metadata_p95_ms INTEGER NOT NULL DEFAULT 0 CHECK(metadata_p95_ms >= 0),"
        "metadata_throughput_per_sec REAL NOT NULL DEFAULT 0.0 "
        "CHECK(metadata_throughput_per_sec >= 0.0),"
        "retry_count INTEGER NOT NULL DEFAULT 0 CHECK(retry_count >= 0),"
        "PRIMARY KEY(session_id, volume_key),"
        "FOREIGN KEY(session_id, volume_key) "
        "REFERENCES scan_discovery_volumes(session_id, volume_key) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_volume_admission ("
        "session_id INTEGER NOT NULL,"
        "volume_key BLOB NOT NULL "
        "CHECK(typeof(volume_key)='blob' AND length(volume_key)>0),"
        "directory_lease_count INTEGER NOT NULL DEFAULT 0 "
        "CHECK(directory_lease_count>=0),"
        "file_lease_count INTEGER NOT NULL DEFAULT 0 CHECK(file_lease_count>=0),"
        "updated_ms INTEGER NOT NULL DEFAULT 0 CHECK(updated_ms>=0),"
        "PRIMARY KEY(session_id,volume_key),"
        "FOREIGN KEY(session_id,volume_key) "
        "REFERENCES scan_discovery_volumes(session_id,volume_key) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_dirs ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "session_id INTEGER NOT NULL,"
        "scope_ordinal INTEGER NOT NULL CHECK(scope_ordinal >= 0),"
        "generation INTEGER NOT NULL CHECK(generation > 0),"
        "relative_path TEXT NOT NULL,"
        "relative_path_key BLOB NOT NULL "
        "CHECK(typeof(relative_path_key) = 'blob' AND length(relative_path_key) > 0),"
        "volume_key BLOB NOT NULL "
        "CHECK(typeof(volume_key) = 'blob' AND length(volume_key) > 0),"
        "directory_file_id BLOB NOT NULL "
        "CHECK(typeof(directory_file_id) = 'blob' AND length(directory_file_id) = 16),"
        "parent_directory_id INTEGER,"
        "state INTEGER NOT NULL DEFAULT 0 CHECK(state BETWEEN 0 AND 3),"
        "lease_token BLOB,"
        "pending_file_jobs INTEGER NOT NULL DEFAULT 0 CHECK(pending_file_jobs >= 0),"
        "retry_count INTEGER NOT NULL DEFAULT 0 CHECK(retry_count >= 0),"
        "error TEXT NOT NULL DEFAULT '',"
        // Automatic re-walks of a failed native directory walk are counted
        // apart from retry_count, which every returned lease also advances.
        "traversal_retry_count INTEGER NOT NULL DEFAULT 0 CHECK(traversal_retry_count >= 0),"
        "cloud_backed INTEGER NOT NULL DEFAULT 0 CHECK(cloud_backed IN (0,1)),"
        "UNIQUE(session_id, scope_ordinal, generation, relative_path_key),"
        "UNIQUE(session_id, id),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE,"
        "FOREIGN KEY(parent_directory_id) REFERENCES scan_discovery_dirs(id) ON DELETE CASCADE,"
        "CHECK((state = 1 AND lease_token IS NOT NULL) OR (state <> 1 AND lease_token IS NULL))"
        ")")))
  {
    return false;
  }
  // Directory completion is propagated through a durable, bounded frontier.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_directory_completion_queue ("
        "session_id INTEGER NOT NULL,"
        "directory_id INTEGER NOT NULL,"
        "queued_ms INTEGER NOT NULL CHECK(queued_ms >= 0),"
        "PRIMARY KEY(session_id, directory_id),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE,"
        "FOREIGN KEY(directory_id) REFERENCES scan_discovery_dirs(id) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_completion_queue_session_insert "
        "BEFORE INSERT ON scan_directory_completion_queue "
        "WHEN NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS directory "
        "WHERE directory.id=NEW.directory_id AND directory.session_id=NEW.session_id) "
        "BEGIN SELECT RAISE(ABORT,'completion queue session mismatch'); END")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_completion_queue_session_update "
        "BEFORE UPDATE OF session_id,directory_id ON scan_directory_completion_queue "
        "WHEN NOT EXISTS(SELECT 1 FROM scan_discovery_dirs AS directory "
        "WHERE directory.id=NEW.directory_id AND directory.session_id=NEW.session_id) "
        "BEGIN SELECT RAISE(ABORT,'completion queue session mismatch'); END")))
  {
    return false;
  }

  // Directory failures are archived separately.  The archive intentionally
  // does not reference the frontier with foreign keys: completed frontier rows
  // are pruned, while issue history is retained until an explicit history clear
  // or scan-index reset.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_directory_issues ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "session_id INTEGER NOT NULL CHECK(session_id > 0),"
        "scope_ordinal INTEGER NOT NULL CHECK(scope_ordinal >= 0),"
        "scope_path_key BLOB NOT NULL "
        "CHECK(typeof(scope_path_key) = 'blob' AND length(scope_path_key) > 0),"
        "directory_path_key BLOB NOT NULL "
        "CHECK(typeof(directory_path_key) = 'blob' AND length(directory_path_key) > 0),"
        "scope_locator TEXT NOT NULL CHECK(scope_locator <> ''),"
        "directory_locator TEXT NOT NULL CHECK(directory_locator <> ''),"
        "reason_category INTEGER NOT NULL CHECK(reason_category BETWEEN 0 AND 3),"
        "reason_text TEXT NOT NULL CHECK(reason_text <> ''),"
        "first_seen_ms INTEGER NOT NULL CHECK(first_seen_ms >= 0),"
        "last_seen_ms INTEGER NOT NULL CHECK(last_seen_ms >= first_seen_ms),"
        "occurrence_count INTEGER NOT NULL DEFAULT 1 CHECK(occurrence_count > 0),"
        // Structured retry and native-failure provenance.
        "failure_code INTEGER NOT NULL DEFAULT -1 CHECK(failure_code >= -1),"
        "failure_operation INTEGER NOT NULL DEFAULT -1 CHECK(failure_operation >= -1),"
        "native_error_domain INTEGER NOT NULL DEFAULT 0 CHECK(native_error_domain >= 0),"
        "native_error INTEGER NOT NULL DEFAULT 0 CHECK(native_error >= 0),"
        "retry_count INTEGER NOT NULL DEFAULT 0 CHECK(retry_count >= 0),"
        "last_retry_ms INTEGER NOT NULL DEFAULT 0 CHECK(last_retry_ms >= 0),"
        "resolution INTEGER NOT NULL DEFAULT 0 CHECK(resolution BETWEEN 0 AND 1),"
        "resolved_ms INTEGER,"
        "failure_detail TEXT NOT NULL DEFAULT '',"
        "UNIQUE(session_id, scope_path_key, directory_path_key, reason_category)"
        ")")))
  {
    return false;
  }

  // Active discovery file rows keep the directory path and canonical path key
  // in the parent directory/scope rows, so normally only the leaf is repeated
  // per file.  relative_path/path_key stay nullable for the full-path lane,
  // used when a directory lease has no scope locator to compose a leaf against.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_files ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "session_id INTEGER NOT NULL,"
        "directory_id INTEGER NOT NULL,"
        "relative_path TEXT,"
        "path_key BLOB,"
        "leaf_name TEXT,"
        "leaf_key BLOB,"
        "volume_serial BLOB NOT NULL "
        "CHECK(typeof(volume_serial) = 'blob' AND length(volume_serial) = 8),"
        "file_id BLOB NOT NULL CHECK(typeof(file_id) = 'blob' AND length(file_id) = 16),"
        "parent_volume_serial BLOB NOT NULL DEFAULT X'0000000000000000' "
        "CHECK(typeof(parent_volume_serial) = 'blob' AND length(parent_volume_serial) = 8),"
        "parent_file_id BLOB NOT NULL DEFAULT X'00000000000000000000000000000000' "
        "CHECK(typeof(parent_file_id) = 'blob' AND length(parent_file_id) = 16),"
        "media_type INTEGER NOT NULL DEFAULT 0 CHECK(media_type BETWEEN 0 AND 2),"
        "size_bytes INTEGER NOT NULL DEFAULT 0 CHECK(size_bytes >= 0),"
        "file_created_ms INTEGER NOT NULL DEFAULT 0,"
        "file_modified_ms INTEGER NOT NULL DEFAULT 0,"
        "file_accessed_ms INTEGER NOT NULL DEFAULT 0,"
        "attributes INTEGER NOT NULL DEFAULT 0,"
        "reparse_tag INTEGER NOT NULL DEFAULT 0,"
        "state INTEGER NOT NULL DEFAULT 0 CHECK(state BETWEEN 0 AND 3),"
        "retry_count INTEGER NOT NULL DEFAULT 0 CHECK(retry_count >= 0),"
        "error TEXT NOT NULL DEFAULT '',"
        "created_ms INTEGER NOT NULL,"
        "updated_ms INTEGER NOT NULL,"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE,"
        "FOREIGN KEY(directory_id) REFERENCES scan_discovery_dirs(id) ON DELETE CASCADE"
        ")")))
  {
    return false;
  }

  // Directory enumeration may discover more files than the active validation
  // queue can safely hold. Keep that excess as durable, restartable spool
  // rows clustered directly on (session_id, directory_id, entry_kind, entry_key)
  // WITHOUT ROWID so promotion, cleanup, and directory cascades seek the
  // primary key without maintaining extra rowid/unique/pending/directory trees.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_file_spool ("
        "session_id INTEGER NOT NULL,"
        "directory_id INTEGER NOT NULL,"
        "entry_kind INTEGER NOT NULL DEFAULT 0 CHECK(entry_kind IN (0, 1)),"
        "entry_key BLOB NOT NULL CHECK(typeof(entry_key) = 'blob' AND length(entry_key) > 0),"
        "relative_path TEXT,"
        "leaf_name TEXT,"
        "volume_serial BLOB NOT NULL "
        "CHECK(typeof(volume_serial) = 'blob' AND length(volume_serial) = 8),"
        "file_id BLOB NOT NULL CHECK(typeof(file_id) = 'blob' AND length(file_id) = 16),"
        "parent_volume_serial BLOB NOT NULL "
        "CHECK(typeof(parent_volume_serial) = 'blob' AND length(parent_volume_serial) = 8),"
        "parent_file_id BLOB NOT NULL "
        "CHECK(typeof(parent_file_id) = 'blob' AND length(parent_file_id) = 16),"
        "media_type INTEGER NOT NULL DEFAULT 0 CHECK(media_type BETWEEN 0 AND 2),"
        "size_bytes INTEGER NOT NULL DEFAULT 0 CHECK(size_bytes >= 0),"
        "file_created_ms INTEGER NOT NULL DEFAULT 0,"
        "file_modified_ms INTEGER NOT NULL DEFAULT 0,"
        "file_accessed_ms INTEGER NOT NULL DEFAULT 0,"
        "attributes INTEGER NOT NULL DEFAULT 0,"
        "reparse_tag INTEGER NOT NULL DEFAULT 0,"
        "created_ms INTEGER NOT NULL,"
        "updated_ms INTEGER NOT NULL,"
        "PRIMARY KEY(session_id, directory_id, entry_kind, entry_key),"
        "CHECK((entry_kind = 0 AND leaf_name IS NOT NULL) OR (entry_kind = 1 AND relative_path IS NOT NULL)),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE,"
        "FOREIGN KEY(session_id, directory_id) REFERENCES scan_discovery_dirs(session_id, id) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  // Sparse retry state leaves the original discovery rows pending and is
  // removed with those rows when a scope is excluded or retired.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_cloud_work ("
        "session_id INTEGER NOT NULL,"
        "work_kind INTEGER NOT NULL CHECK(work_kind IN(0,1)),"
        "work_id INTEGER NOT NULL CHECK(work_id>0),"
        "file_id INTEGER, directory_id INTEGER,"
        "scope_ordinal INTEGER NOT NULL CHECK(scope_ordinal>=0),"
        "directory_path_key BLOB NOT NULL,"
        "file_path_key BLOB, file_leaf_key BLOB,"
        "generation INTEGER NOT NULL CHECK(generation>0),"
        "physical_file_id BLOB NOT NULL CHECK(length(physical_file_id)=16),"
        "lease_token BLOB,"
        "attempt_token BLOB NOT NULL CHECK(length(attempt_token)>0),"
        "retry_count INTEGER NOT NULL DEFAULT 0 CHECK(retry_count>=0),"
        "next_retry_ms INTEGER NOT NULL DEFAULT 0 CHECK(next_retry_ms>=0),"
        "rediscovery_required INTEGER NOT NULL DEFAULT 0 CHECK(rediscovery_required IN(0,1)),"
        "reason TEXT NOT NULL DEFAULT '',"
        "PRIMARY KEY(session_id,work_kind,work_id),"
        "CHECK((work_kind=0 AND (file_id=work_id OR file_id IS NULL) AND directory_id IS NULL) OR "
        "(work_kind=1 AND (directory_id=work_id OR directory_id IS NULL) AND file_id IS NULL)),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE,"
        "FOREIGN KEY(file_id) REFERENCES scan_discovery_files(id) ON DELETE SET NULL,"
        "FOREIGN KEY(directory_id) REFERENCES scan_discovery_dirs(id) ON DELETE SET NULL"
        ") WITHOUT ROWID"))
      || !execSql(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_scan_discovery_cloud_file "
        "ON scan_discovery_cloud_work(file_id) WHERE file_id IS NOT NULL"))
      || !execSql(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_scan_discovery_cloud_directory "
        "ON scan_discovery_cloud_work(directory_id) WHERE directory_id IS NOT NULL"))
      || !execSql(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_cloud_file_finished "
        "AFTER UPDATE OF state ON scan_discovery_files WHEN NEW.state IN(2,3) "
        "BEGIN DELETE FROM scan_discovery_cloud_work "
        "WHERE session_id=NEW.session_id AND work_kind=0 AND work_id=NEW.id; END"))
      || !execSql(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_cloud_file_returned "
        "AFTER UPDATE OF state ON scan_discovery_files WHEN OLD.state=1 AND NEW.state=0 "
        "BEGIN UPDATE scan_discovery_cloud_work SET attempt_token=randomblob(16) "
        "WHERE session_id=NEW.session_id AND work_kind=0 AND work_id=NEW.id; END"))
      || !execSql(QStringLiteral(
        "CREATE TRIGGER IF NOT EXISTS trg_scan_cloud_directory_finished "
        "AFTER UPDATE OF state ON scan_discovery_dirs WHEN NEW.state=3 "
        "BEGIN DELETE FROM scan_discovery_cloud_work "
        "WHERE session_id=NEW.session_id AND work_kind=1 AND work_id=NEW.id; END")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_scan_discovery_files_leaf_unique "
        "ON scan_discovery_files(session_id,directory_id,leaf_key) "
        "WHERE leaf_key IS NOT NULL AND length(leaf_key)>0")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_scan_discovery_files_full_path_unique "
        "ON scan_discovery_files(session_id,path_key) "
        "WHERE leaf_key IS NULL AND path_key IS NOT NULL AND length(path_key)>0")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_scan_discovery_file_spool_full_path_unique "
        "ON scan_discovery_file_spool(session_id,entry_key) "
        "WHERE entry_kind = 1")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_change_queue ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "session_id INTEGER NOT NULL,"
        "volume_key BLOB NOT NULL "
        "CHECK(typeof(volume_key) = 'blob' AND length(volume_key) > 0),"
        "usn INTEGER NOT NULL CHECK(usn >= 0),"
        "reason_mask INTEGER NOT NULL CHECK(reason_mask >= 0),"
        "file_id BLOB NOT NULL CHECK(typeof(file_id) = 'blob' AND length(file_id) = 16),"
        "parent_file_id BLOB NOT NULL "
        "CHECK(typeof(parent_file_id) = 'blob' AND length(parent_file_id) = 16),"
        "old_path_key BLOB,"
        "new_path_key BLOB,"
        "change_kind INTEGER NOT NULL CHECK(change_kind BETWEEN 0 AND 4),"
        "state INTEGER NOT NULL DEFAULT 0 CHECK(state BETWEEN 0 AND 2),"
        "error TEXT NOT NULL DEFAULT '',"
        "UNIQUE(session_id, volume_key, usn, file_id, reason_mask),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE"
        ")")))
  {
    return false;
  }

  // Early candidate-plan closure needs a durable distinction between
  // journal ownership and cache publication.  The witness freezes the
  // immutable J1/identity and advances only a materialization cursor; the
  // disposition table records bounded obligations without changing
  // scan_change_queue.state or the applied volume cursor.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_journal_materialization_witness ("
        "session_id INTEGER NOT NULL,"
        "volume_key BLOB NOT NULL CHECK(typeof(volume_key)='blob' AND length(volume_key)>0),"
        "generation INTEGER NOT NULL CHECK(generation>0),"
        "authorization_epoch INTEGER NOT NULL CHECK(authorization_epoch>=0),"
        "configuration_digest BLOB NOT NULL "
        "CHECK(typeof(configuration_digest)='blob' AND length(configuration_digest)>0),"
        "volume_serial BLOB NOT NULL "
        "CHECK(typeof(volume_serial)='blob' AND length(volume_serial)=8),"
        "journal_id BLOB NOT NULL CHECK(typeof(journal_id)='blob' AND length(journal_id)>0),"
        "fixed_fence_usn INTEGER NOT NULL CHECK(fixed_fence_usn>=0),"
        "initial_cursor_usn INTEGER NOT NULL DEFAULT -1 CHECK(initial_cursor_usn>=-1),"
        "materialized_cursor_usn INTEGER NOT NULL CHECK(materialized_cursor_usn>=0),"
        "all_obligations_owned INTEGER NOT NULL DEFAULT 0 "
        "CHECK(all_obligations_owned IN (0,1)),"
        "created_ms INTEGER NOT NULL CHECK(created_ms>=0),"
        "updated_ms INTEGER NOT NULL CHECK(updated_ms>=created_ms),"
        "PRIMARY KEY(session_id,volume_key),"
        "CHECK(fixed_fence_usn>=materialized_cursor_usn),"
        "FOREIGN KEY(session_id,volume_key) REFERENCES "
        "scan_discovery_volumes(session_id,volume_key) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_journal_materialization_dispositions ("
        "session_id INTEGER NOT NULL,"
        "volume_key BLOB NOT NULL CHECK(typeof(volume_key)='blob' AND length(volume_key)>0),"
        "queue_id INTEGER NOT NULL CHECK(queue_id>0),"
        "usn INTEGER NOT NULL CHECK(usn>=0),"
        "path_key BLOB NOT NULL CHECK(typeof(path_key)='blob'),"
        "operation INTEGER NOT NULL CHECK(operation BETWEEN 0 AND 4),"
        "disposition INTEGER NOT NULL CHECK(disposition BETWEEN 0 AND 3),"
        "candidate_id INTEGER NOT NULL DEFAULT 0 CHECK(candidate_id>=0),"
        "candidate_kind INTEGER NOT NULL DEFAULT 0 CHECK(candidate_kind BETWEEN 0 AND 1),"
        "obligation TEXT NOT NULL DEFAULT '',"
        "created_ms INTEGER NOT NULL CHECK(created_ms>=0),"
        "updated_ms INTEGER NOT NULL CHECK(updated_ms>=created_ms),"
        "PRIMARY KEY(session_id,volume_key,queue_id,path_key,operation),"
        "FOREIGN KEY(session_id,volume_key) REFERENCES "
        "scan_discovery_journal_materialization_witness(session_id,volume_key) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  // A journal-only candidate is a bounded validation obligation without a
  // synthetic directory row.  Its immutable admission identity is separate
  // from the mutable current lease owner so a restarted operation can adopt
  // pending rows safely.  Terminal rows are retained for replay/audit; only
  // pending/leased rows participate in the active path-owner constraint.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_discovery_journal_candidates ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "session_id INTEGER NOT NULL CHECK(session_id>0),"
        "generation INTEGER NOT NULL CHECK(generation>0),"
        "scope_ordinal INTEGER NOT NULL CHECK(scope_ordinal>=0),"
        "volume_key BLOB NOT NULL CHECK(typeof(volume_key)='blob' AND length(volume_key)>0),"
        "path TEXT NOT NULL CHECK(path<>''),"
        "path_key BLOB NOT NULL CHECK(typeof(path_key)='blob' AND length(path_key)>0),"
        "relative_path TEXT NOT NULL CHECK(relative_path<>''),"
        "volume_serial BLOB NOT NULL "
        "CHECK(typeof(volume_serial)='blob' AND length(volume_serial)=8),"
        "file_id BLOB NOT NULL CHECK(typeof(file_id)='blob' AND length(file_id)=16),"
        "parent_volume_serial BLOB NOT NULL "
        "CHECK(typeof(parent_volume_serial)='blob' AND length(parent_volume_serial)=8),"
        "parent_file_id BLOB NOT NULL "
        "CHECK(typeof(parent_file_id)='blob' AND length(parent_file_id)=16),"
        "media_type INTEGER NOT NULL CHECK(media_type BETWEEN 0 AND 2),"
        "size_bytes INTEGER NOT NULL CHECK(size_bytes>=0),"
        "file_created_ms INTEGER NOT NULL CHECK(file_created_ms>=0),"
        "file_modified_ms INTEGER NOT NULL CHECK(file_modified_ms>=0),"
        "file_accessed_ms INTEGER NOT NULL CHECK(file_accessed_ms>=0),"
        "attributes INTEGER NOT NULL CHECK(attributes>=0),"
        "source_usn INTEGER NOT NULL CHECK(source_usn>=0),"
        "operation INTEGER NOT NULL CHECK(operation BETWEEN 0 AND 4),"
        "admission_scan_run_id INTEGER NOT NULL CHECK(admission_scan_run_id>=0),"
        "operation_id TEXT NOT NULL CHECK(operation_id<>''),"
        "state INTEGER NOT NULL DEFAULT 0 CHECK(state BETWEEN 0 AND 3),"
        "lease_run_id INTEGER NOT NULL DEFAULT 0 CHECK(lease_run_id>=0),"
        "lease_token BLOB,"
        "error TEXT NOT NULL DEFAULT '',"
        "created_ms INTEGER NOT NULL CHECK(created_ms>=0),"
        "updated_ms INTEGER NOT NULL CHECK(updated_ms>=created_ms),"
        "UNIQUE(session_id,generation,volume_key,source_usn,operation,path_key),"
        "FOREIGN KEY(session_id) REFERENCES scan_discovery_sessions(id) ON DELETE CASCADE,"
        "CHECK((state=1 AND lease_run_id>0 AND lease_token IS NOT NULL "
        "AND length(lease_token)>0) OR "
        "(state<>1 AND lease_run_id=0 AND lease_token IS NULL))"
        ")")))
  {
    return false;
  }

  // A journal lane run owns staged rows until its page publication succeeds.
  // This marker is intentionally independent of scan_runs so recovery can
  // identify and discard an unfinished journal stage even when the enclosing
  // scan_runs row is already gone.  It is retained across
  // lease return/adoption and removed only by the publication transaction.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_journal_stage_run_markers ("
        "scan_run_id INTEGER PRIMARY KEY CHECK(scan_run_id>0),"
        "session_id INTEGER NOT NULL CHECK(session_id>0),"
        "generation INTEGER NOT NULL CHECK(generation>0),"
        "lease_run_id INTEGER NOT NULL CHECK(lease_run_id>0),"
        "lease_token BLOB NOT NULL CHECK(typeof(lease_token)='blob' "
        "AND length(lease_token)>0),"
        "created_ms INTEGER NOT NULL CHECK(created_ms>=0),"
        "updated_ms INTEGER NOT NULL CHECK(updated_ms>=created_ms)"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  // A Prepared slot leases ordinary discovery-file rows, whose compact state
  // column intentionally has no worker token.  Keep one bounded exact-ID
  // ownership record per staged run so startup recovery can discard staged
  // rows and return only that slot's leases.  This table deliberately has no
  // scan_runs foreign key: an empty/reserved run may be deleted before the
  // marker is cleared after exact lease settlement.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS scan_prepared_stage_run_markers ("
        "scan_run_id INTEGER PRIMARY KEY CHECK(scan_run_id>0),"
        "session_id INTEGER NOT NULL CHECK(session_id>0),"
        "generation INTEGER NOT NULL CHECK(generation>0),"
        "lease_run_id INTEGER NOT NULL CHECK(lease_run_id>0),"
        "lease_token BLOB NOT NULL CHECK(typeof(lease_token)='blob' "
        "AND length(lease_token)>0),"
        "leased_file_ids BLOB NOT NULL CHECK(typeof(leased_file_ids)='blob' "
        "AND length(leased_file_ids)>0 AND length(leased_file_ids)<=1376256),"
        "created_ms INTEGER NOT NULL CHECK(created_ms>=0),"
        "updated_ms INTEGER NOT NULL CHECK(updated_ms>=created_ms)"
        ") WITHOUT ROWID"))
      || !execSql(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_scan_prepared_stage_run_markers_session "
        "ON scan_prepared_stage_run_markers(session_id,scan_run_id)")))
  {
    return false;
  }

  // The idle cache-verification sweep table stores only a durable keyset cursor and aggregate counters;
  // per-file state is kept only for rows that could not be proven current.
  // This keeps the 21M-row cache bounded without turning the verifier into a
  // second copy of files.
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS cache_validation_sweeps ("
        "scope_path_key BLOB PRIMARY KEY "
        "CHECK(typeof(scope_path_key) = 'blob' AND length(scope_path_key) > 0),"
        "scope_locator TEXT NOT NULL CHECK(scope_locator <> ''),"
        "root_volume_serial INTEGER NOT NULL DEFAULT 0,"
        "root_file_id BLOB NOT NULL DEFAULT X'00000000000000000000000000000000' "
        "CHECK(typeof(root_file_id) = 'blob' AND length(root_file_id) = 16),"
        "cursor_path_key BLOB NOT NULL DEFAULT X'',"
        "cursor_rowid INTEGER NOT NULL DEFAULT 0 CHECK(cursor_rowid >= 0),"
        "state INTEGER NOT NULL DEFAULT 0 CHECK(state BETWEEN 0 AND 2),"
        "last_started_ms INTEGER NOT NULL DEFAULT 0 CHECK(last_started_ms >= 0),"
        "last_completed_ms INTEGER NOT NULL DEFAULT 0 CHECK(last_completed_ms >= 0),"
        "checked_count INTEGER NOT NULL DEFAULT 0 CHECK(checked_count >= 0),"
        "removed_count INTEGER NOT NULL DEFAULT 0 CHECK(removed_count >= 0),"
        "changed_count INTEGER NOT NULL DEFAULT 0 CHECK(changed_count >= 0),"
        "unresolved_count INTEGER NOT NULL DEFAULT 0 CHECK(unresolved_count >= 0),"
        "availability INTEGER NOT NULL DEFAULT 0 CHECK(availability BETWEEN 0 AND 2),"
        "last_error TEXT NOT NULL DEFAULT '',"
        "next_due_ms INTEGER NOT NULL DEFAULT 0 CHECK(next_due_ms >= 0)"
        ") WITHOUT ROWID")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS intrinsic_protected_prune_state ("
        "id INTEGER PRIMARY KEY CHECK(id=1),"
        "table_index INTEGER NOT NULL DEFAULT 0 CHECK(table_index>=0),"
        "cursor_rowid INTEGER NOT NULL DEFAULT 0 CHECK(cursor_rowid>=0),"
        "cursor_key BLOB NOT NULL DEFAULT X''"
        ")")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS cache_validation_findings ("
        "path_key BLOB PRIMARY KEY "
        "CHECK(typeof(path_key) = 'blob' AND length(path_key) > 0),"
        "path TEXT NOT NULL CHECK(path <> ''),"
        "scope_path_key BLOB NOT NULL "
        "CHECK(typeof(scope_path_key) = 'blob' AND length(scope_path_key) > 0),"
        "scope_locator TEXT NOT NULL CHECK(scope_locator <> ''),"
        "reason INTEGER NOT NULL CHECK(reason BETWEEN 0 AND 4),"
        "detail TEXT NOT NULL DEFAULT '',"
        "first_seen_ms INTEGER NOT NULL CHECK(first_seen_ms >= 0),"
        "last_seen_ms INTEGER NOT NULL CHECK(last_seen_ms >= first_seen_ms),"
        "occurrence_count INTEGER NOT NULL DEFAULT 1 CHECK(occurrence_count > 0),"
        "resolved_ms INTEGER"
        ") WITHOUT ROWID")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS cache_validation_requeue ("
        "path_key BLOB PRIMARY KEY "
        "CHECK(typeof(path_key) = 'blob' AND length(path_key) > 0),"
        "path TEXT NOT NULL CHECK(path <> ''),"
        "reason INTEGER NOT NULL DEFAULT 2 CHECK(reason BETWEEN 0 AND 4),"
        "queued_ms INTEGER NOT NULL CHECK(queued_ms >= 0),"
        "attempt_count INTEGER NOT NULL DEFAULT 0 CHECK(attempt_count >= 0),"
        "state INTEGER NOT NULL DEFAULT 0 CHECK(state BETWEEN 0 AND 2),"
        "last_error TEXT NOT NULL DEFAULT ''"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS cache_validation_runs ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "configuration_digest BLOB NOT NULL "
        "CHECK(typeof(configuration_digest) = 'blob' AND length(configuration_digest) = 32),"
        "target_generation INTEGER NOT NULL DEFAULT 0 CHECK(target_generation >= 0),"
        "mode INTEGER NOT NULL DEFAULT 1 CHECK(mode BETWEEN 0 AND 1),"
        "ordering INTEGER NOT NULL DEFAULT 1 CHECK(ordering BETWEEN 0 AND 1),"
        "state INTEGER NOT NULL DEFAULT 0 CHECK(state BETWEEN 0 AND 10),"
        "created_ms INTEGER NOT NULL CHECK(created_ms >= 0),"
        "started_ms INTEGER NOT NULL DEFAULT 0 CHECK(started_ms >= 0),"
        "updated_ms INTEGER NOT NULL DEFAULT 0 CHECK(updated_ms >= 0),"
        "finished_ms INTEGER NOT NULL DEFAULT 0 CHECK(finished_ms >= 0),"
        "checked_count INTEGER NOT NULL DEFAULT 0 CHECK(checked_count >= 0),"
        "remaining_count INTEGER NOT NULL DEFAULT -1 CHECK(remaining_count >= -1),"
        "removed_count INTEGER NOT NULL DEFAULT 0 CHECK(removed_count >= 0),"
        "changed_count INTEGER NOT NULL DEFAULT 0 CHECK(changed_count >= 0),"
        "unresolved_count INTEGER NOT NULL DEFAULT 0 CHECK(unresolved_count >= 0),"
        "current_scope_path_key BLOB,"
        "last_error TEXT NOT NULL DEFAULT ''"
        ")")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE TABLE IF NOT EXISTS cache_validation_run_scopes ("
        "run_id INTEGER NOT NULL,"
        "scope_path_key BLOB NOT NULL "
        "CHECK(typeof(scope_path_key) = 'blob' AND length(scope_path_key) > 0),"
        "scope_locator TEXT NOT NULL CHECK(scope_locator <> ''),"
        "root_volume_serial INTEGER NOT NULL DEFAULT 0,"
        "root_file_id BLOB NOT NULL DEFAULT X'00000000000000000000000000000000' "
        "CHECK(typeof(root_file_id) = 'blob' AND length(root_file_id) = 16),"
        "ordering_lane INTEGER NOT NULL DEFAULT 0 CHECK(ordering_lane BETWEEN 0 AND 1),"
        "timestamp_lane INTEGER NOT NULL DEFAULT 0 CHECK(timestamp_lane BETWEEN 0 AND 1),"
        "cursor_path_key BLOB NOT NULL DEFAULT X'',"
        "cursor_rowid INTEGER NOT NULL DEFAULT 0 CHECK(cursor_rowid >= 0),"
        "cursor_last_attempt_ms INTEGER NOT NULL DEFAULT 0 CHECK(cursor_last_attempt_ms >= 0),"
        "cursor_last_successful_ms INTEGER NOT NULL DEFAULT 0 CHECK(cursor_last_successful_ms >= 0),"
        "cursor_first_indexed_ms INTEGER NOT NULL DEFAULT 0 CHECK(cursor_first_indexed_ms >= 0),"
        "state INTEGER NOT NULL DEFAULT 0 CHECK(state BETWEEN 0 AND 10),"
        "checked_count INTEGER NOT NULL DEFAULT 0 CHECK(checked_count >= 0),"
        "remaining_count INTEGER NOT NULL DEFAULT -1 CHECK(remaining_count >= -1),"
        "removed_count INTEGER NOT NULL DEFAULT 0 CHECK(removed_count >= 0),"
        "changed_count INTEGER NOT NULL DEFAULT 0 CHECK(changed_count >= 0),"
        "unresolved_count INTEGER NOT NULL DEFAULT 0 CHECK(unresolved_count >= 0),"
        "last_attempt_ms INTEGER NOT NULL DEFAULT 0 CHECK(last_attempt_ms >= 0),"
        "completed_ms INTEGER NOT NULL DEFAULT 0 CHECK(completed_ms >= 0),"
        "last_error TEXT NOT NULL DEFAULT '',"
        "PRIMARY KEY(run_id, scope_path_key),"
        "FOREIGN KEY(run_id) REFERENCES cache_validation_runs(id) ON DELETE CASCADE"
        ") WITHOUT ROWID")))
  {
    return false;
  }

  const QStringList discoveryIndexes{
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_sessions_state "
      "ON scan_discovery_sessions(state, updated_ms, id)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_scopes_volume "
      "ON scan_discovery_scopes(session_id, volume_key, scope_kind, ordinal)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_dirs_frontier "
      "ON scan_discovery_dirs(session_id, state, id)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_dirs_volume "
      "ON scan_discovery_dirs(session_id, volume_key, state, id)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_dirs_scope_progress "
      "ON scan_discovery_dirs(session_id, scope_ordinal, state, error)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_dirs_parent_state "
      "ON scan_discovery_dirs(parent_directory_id, state)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_dirs_ready_completion "
      "ON scan_discovery_dirs(session_id, pending_file_jobs, id) WHERE state = 2"),
    // Directory deletion is protected by the completion queue's
    // directory_id foreign key.  The primary key is session-first, so keep a
    // directory-first child index for SQLite's per-parent cascade lookup.
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_directory_completion_queue_directory "
      "ON scan_directory_completion_queue(directory_id)"),
    // A large directory remains leased while its bounded discovery chunks are
    // published. Its already-published file prefix is safe to validate before
    // the native walker reaches the end, so keep that lane indexed as well.
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_dirs_volume_pending_files_active "
      "ON scan_discovery_dirs(session_id, volume_key, id) "
      "WHERE state IN (0, 1, 2) AND pending_file_jobs > 0"),
    // Deferred-file promotion must retain an in-flight directory whose
    // pending counter is still zero (chunked enumeration publishes its spool
    // rows before the terminal directory boundary recalculates that count),
    // while excluding completed/empty directories.  Keep the exact safe
    // predicate in a partial index so a large completed frontier cannot be
    // walked for every bounded promotion page.
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_dirs_volume_spool_promotable "
      "ON scan_discovery_dirs(session_id, volume_key, state, id) "
      "WHERE state = 1 OR (state IN (0, 2) AND pending_file_jobs > 0)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_volume_deferrals_updated "
      "ON scan_discovery_volume_deferrals(session_id, is_deferred, updated_ms DESC, volume_key)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_volume_admission_directory "
      "ON scan_discovery_volume_admission(session_id,directory_lease_count,volume_key)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_volume_admission_file "
      "ON scan_discovery_volume_admission(session_id,file_lease_count,volume_key)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_directory_issues_page "
      "ON scan_directory_issues(session_id, last_seen_ms DESC, id DESC)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_directory_issues_active_session "
      "ON scan_directory_issues(session_id, resolution)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_directory_issues_history "
      "ON scan_directory_issues(last_seen_ms DESC, id DESC)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_directory_issues_scope "
      "ON scan_directory_issues(scope_path_key, reason_category, last_seen_ms DESC, id DESC)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_directory_issues_retry "
      "ON scan_directory_issues(session_id, reason_category, resolution, last_seen_ms, id)"),
    // Directory-issue recovery rotates through active rows by their last
    // probe, then looks up each row's terminal frontier row by path key.  Only
    // rows carrying an error can be such a terminal row, so the partial index
    // stays tiny even for multi-million-row frontiers.
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_directory_issues_recovery "
      "ON scan_directory_issues(session_id, resolution, last_retry_ms, last_seen_ms, id)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_dirs_issue_frontier "
      "ON scan_discovery_dirs(session_id, scope_ordinal, relative_path_key) "
      "WHERE error <> ''"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_files_pending "
      "ON scan_discovery_files(session_id, state, id)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_files_directory "
      "ON scan_discovery_files(directory_id, state, id)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_change_queue_pending "
      "ON scan_change_queue(session_id, volume_key, state, usn, id)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_materialization_normal_candidate "
      "ON scan_discovery_journal_materialization_dispositions(session_id,candidate_id) "
      "WHERE candidate_kind=0 AND candidate_id>0"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_journal_materialization_page "
      "ON scan_discovery_journal_materialization_dispositions(session_id,volume_key,usn,queue_id)"),
    QStringLiteral(
      "CREATE UNIQUE INDEX IF NOT EXISTS idx_scan_discovery_journal_candidates_active_path "
      "ON scan_discovery_journal_candidates(session_id,generation,path_key) "
      "WHERE state IN (0,1)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_journal_candidates_pending "
      "ON scan_discovery_journal_candidates(session_id,generation,state,source_usn,id) "
      "WHERE state=0"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_journal_candidates_lease "
      "ON scan_discovery_journal_candidates(session_id,generation,lease_run_id,state,id) "
      "WHERE state=1"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_scan_discovery_journal_candidates_scope "
      "ON scan_discovery_journal_candidates(session_id,generation,volume_key,scope_ordinal,id)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_cache_validation_findings_scope "
      "ON cache_validation_findings(scope_path_key, resolved_ms, last_seen_ms DESC)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_cache_validation_findings_active "
      "ON cache_validation_findings(resolved_ms, last_seen_ms DESC)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_cache_validation_findings_unresolved_path "
      "ON cache_validation_findings(path) WHERE resolved_ms IS NULL"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_cache_validation_requeue_pending "
      "ON cache_validation_requeue(state, queued_ms, path_key)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_cache_validation_runs_state "
      "ON cache_validation_runs(state,updated_ms,id)"),
    QStringLiteral(
      "CREATE INDEX IF NOT EXISTS idx_cache_validation_run_scopes_cursor "
      "ON cache_validation_run_scopes(run_id,state,cursor_path_key,cursor_rowid)"),
  };
  for (const QString& indexSql : discoveryIndexes)
  {
    if (!execSql(indexSql))
    {
      return false;
    }
  }

  // A manual verifier is resumable, but a process cannot prove that a helper
  // was still alive across restart.  Convert abandoned active states to
  // Interrupted while retaining each durable cursor and counter.  The
  // controller can offer Resume from this boundary on the next launch.
  if (!execSql(QStringLiteral(
        "UPDATE cache_validation_runs SET state=6,"
        "updated_ms=MAX(updated_ms,CAST(strftime('%s','now') AS INTEGER)*1000),"
        "last_error=CASE WHEN last_error='' THEN "
        "'The previous manual cache verification ended before its next safe boundary.' "
        "ELSE last_error END WHERE state IN (1,2,3,5)")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "UPDATE cache_validation_run_scopes SET state=6,"
        "last_error=CASE WHEN last_error='' THEN "
        "'The previous manual cache verification ended before its next safe boundary.' "
        "ELSE last_error END WHERE state IN (1,2,3,5)")))
  {
    return false;
  }

  if (!execSql(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_scan_stage_group "
        "ON scan_stage_files(last_seen_run, media_type, hash, size_bytes, width, height) "
        "WHERE typeof(hash) = 'blob' AND length(hash) = 32")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_scan_stage_skip "
        "ON scan_stage_files(last_seen_run, skip_reason, dir_id, leaf_name)")))
  {
    return false;
  }
  if (!execSql(QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_scan_stage_physical_identity "
        "ON scan_stage_files(last_seen_run, volume_serial, physical_file_id) "
        "WHERE volume_serial <> 0 AND length(physical_file_id) = 16")))
  {
    return false;
  }

  if (!ensureScanPublishFileIndexes(db, errorMessage))
  {
    return false;
  }

  // A verifier is an idle, resumable operation.  A process that ended while
  // it was checking a scope must not leave that scope looking permanently
  // active on the next launch.  Keep its canonical cursor and counters, but
  // return the durable row to the queued/idle state so the maintenance
  // scheduler can resume it.  No scan rows or cached hashes are touched.
  if (!execSql(QStringLiteral(
        "UPDATE cache_validation_sweeps SET state=0,next_due_ms=0,last_error="
        "CASE WHEN last_error='' THEN "
        "'The previous cache verification ended before this scope completed; queued to resume.' "
        "ELSE last_error END WHERE state=1")))
  {
    return false;
  }

  // After the strict reset gate, so it can never request a reset, and before
  // recovery, so recovery writes change the results revision.
  ensureResultsRevisionObjects(db);

  // Keep the base schema non-cancellable so a pre-cancelled scan still leaves an
  // initialized empty database. Cancellation is honored before heavier repair or
  // recovery work that can extend shutdown latency.
  if (cancellationRequested())
  {
    return cancelSchema();
  }

  if (!recoverFilesFromIncompleteRuns(db, errorMessage, cancelToken))
  {
    return false;
  }

  // The scoped group-load, cleanup-cursor, generic-group, duplicate-load,
  // and superseded pending-files discovery indexes were retired in favor of
  // idx_files_path_key_unique, idx_files_group_active, and
  // idx_scan_discovery_dirs_volume_pending_files_active. Dropping by name covers
  // either publication-swap orientation and keeps an existing baseline cache
  // valid without a clean reset.
  if (
    !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_files_scope_duplicate_group_load"))
    || !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_scan_publish_scope_duplicate_group_load"))
    || !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_files_cleanup_cursor"))
    || !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_scan_publish_cleanup_cursor"))
    || !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_files_group"))
    || !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_scan_publish_group"))
    || !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_files_duplicate_group_load"))
    || !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_scan_publish_duplicate_group_load"))
    || !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_files_duplicate_file_path_load"))
    || !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_scan_publish_duplicate_file_path_load"))
    || !execSql(QStringLiteral("DROP INDEX IF EXISTS idx_scan_discovery_dirs_volume_pending_files")))
  {
    return false;
  }

  if (!executeSchemaIndexStatements(
        db, canonicalPublicationIndexStatements(), errorMessage))
  {
    return false;
  }

  // The version is written last, so a baseline initialization interrupted
  // part-way is completed by the next startup instead of being accepted. A
  // pre-existing file that is not our baseline never gets stamped: the strict
  // layout gate routes it to the confirmed clean reset instead.
  if (schemaVersion == 0)
  {
    bool layoutValid = false;
    if (!currentStorageLayoutIsValid(db, &layoutValid, errorMessage))
    {
      return false;
    }
    if (!layoutValid)
    {
      if (maintenanceStatus != nullptr)
      {
        maintenanceStatus->cleanResetRequired = true;
      }
      return true;
    }
    if (!writeDatabaseSchemaVersion(db, kCurrentDatabaseSchemaVersion, errorMessage))
    {
      return false;
    }
  }

  if (cancellationRequested())
  {
    return cancelSchema();
  }
  return true;
}

bool ensureFileDirectoryId(
  QSqlDatabase& db,
  const QString& dirPath,
  const QByteArray& dirKey,
  qint64* dirId,
  QString* errorMessage)
{
  if (dirId != nullptr)
  {
    *dirId = 0;
  }
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || dirPath.isEmpty() || dirKey.isEmpty() || dirId == nullptr)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("Invalid arguments for file directory resolution.");
    }
    return false;
  }

  QSqlQuery lookup(db);
  if (!lookup.prepare(
        QStringLiteral("SELECT dir_id FROM file_directories WHERE dir_key = ? LIMIT 1")))
  {
    setSqlError(lookup, errorMessage);
    return false;
  }
  lookup.bindValue(0, dirKey);
  if (!lookup.exec())
  {
    setSqlError(lookup, errorMessage);
    return false;
  }
  if (lookup.next())
  {
    const qint64 resolved = lookup.value(0).toLongLong();
    if (resolved > 0)
    {
      *dirId = resolved;
      return true;
    }
  }
  lookup.finish();

  QSqlQuery insert(db);
  if (!insert.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO file_directories(dir_path, dir_key) VALUES(?, ?)")))
  {
    setSqlError(insert, errorMessage);
    return false;
  }
  insert.bindValue(0, dirPath);
  insert.bindValue(1, dirKey);
  if (!insert.exec())
  {
    setSqlError(insert, errorMessage);
    return false;
  }
  insert.finish();

  if (!lookup.exec())
  {
    setSqlError(lookup, errorMessage);
    return false;
  }
  if (lookup.next())
  {
    const qint64 resolved = lookup.value(0).toLongLong();
    if (resolved > 0)
    {
      *dirId = resolved;
      return true;
    }
  }
  if (errorMessage != nullptr && errorMessage->isEmpty())
  {
    *errorMessage = QStringLiteral("The file directory row could not be resolved.");
  }
  return false;
}

std::optional<qint64> lookupFileDirectoryId(
  const QSqlDatabase& db, const QByteArray& dirKey, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  if (!db.isOpen() || dirKey.isEmpty())
  {
    return std::nullopt;
  }
  QSqlQuery query(db);
  if (!query.prepare(
        QStringLiteral("SELECT dir_id FROM file_directories WHERE dir_key = ? LIMIT 1")))
  {
    setSqlError(query, errorMessage);
    return std::nullopt;
  }
  query.bindValue(0, dirKey);
  if (!query.exec())
  {
    setSqlError(query, errorMessage);
    return std::nullopt;
  }
  if (!query.next())
  {
    return std::nullopt;
  }
  const qint64 resolved = query.value(0).toLongLong();
  return resolved > 0 ? std::optional<qint64>(resolved) : std::nullopt;
}

bool ensureFileDirectoryForPath(
  QSqlDatabase& db, QStringView path, qint64* dirId, QString* leafName, QString* errorMessage)
{
  if (dirId != nullptr)
  {
    *dirId = 0;
  }
  if (leafName != nullptr)
  {
    leafName->clear();
  }
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }
  const auto split = splitCanonicalFilePath(path);
  if (!split)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The file path cannot be normalized to a directory and leaf.");
    }
    return false;
  }
  if (leafName != nullptr)
  {
    *leafName = split->leafName;
  }
  return ensureFileDirectoryId(db, split->dirPath, split->dirKey, dirId, errorMessage);
}

}  // namespace dedup
