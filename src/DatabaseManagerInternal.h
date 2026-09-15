#pragma once

#include "DatabaseManager.h"

#include <QtCore/QVariant>

namespace dedup::db_internal {

[[nodiscard]] bool tableExists(
  QSqlDatabase& database, const QString& schema, const QString& table, QString* errorMessage);

[[nodiscard]] std::optional<QByteArray> sha256DigestForDatabase(const QString& hashHex);

[[nodiscard]] std::optional<QString> sha256HexFromDatabaseValue(const QVariant& value);

[[nodiscard]] QString duplicateGroupOrderByClause(int sortMode);

[[nodiscard]] bool isValidMediaTypeValue(int value) noexcept;

[[nodiscard]] QString validHashWhereClause();

[[nodiscard]] QString validPathIdentityWhereClause();

[[nodiscard]] QString filePathSqlExpr();

[[nodiscard]] QString intrinsicProtectedPathSqlClause(const QString& pathExpression);

[[nodiscard]] QString cacheValidationFindingsWhereClause(const QSqlDatabase& db);

[[nodiscard]] QString cacheValidationSweepsWhereClause(const QSqlDatabase& db);

[[nodiscard]] QString cacheValidationActiveWhereClause(const QSqlDatabase& db);

[[nodiscard]] QString completedRunWhereClause();

[[nodiscard]] QString duplicateGroupsSummaryEligibleDirsDdl();

[[nodiscard]] QString duplicateGroupsSummaryEligibleDirsSql(
  const QSqlDatabase& db,
  const QStringList& scopes,
  const QStringList& excludedScopes);

[[nodiscard]] QString duplicateGroupsAggregateSql(
  const QSqlDatabase& db,
  dedup::MediaMode mode,
  const QStringList& scopes,
  const QStringList& excludedScopes,
  DatabaseManager::DuplicateGroupsAggregateSource source,
  bool skipFindingsFilter = false);

[[nodiscard]] QString duplicateGroupsSummaryGroupsDdl();

[[nodiscard]] QString duplicateGroupsSummaryMetaDdl();

[[nodiscard]] QString duplicateGroupsSummaryCandidatesSql(dedup::MediaMode mode);

[[nodiscard]] bool beginResultsRevisionLink(
  QSqlDatabase& db, std::optional<qint64>* linkSeq, QString* errorMessage);

[[nodiscard]] bool finishResultsRevisionLink(
  QSqlDatabase& db,
  qint64 linkSeq,
  const QStringList& groupKeys,
  bool groupKeyCaptureComplete,
  QString* errorMessage);

[[nodiscard]] QString deleteFilesByPathKeySql(int pairCount, bool returnGroupSignatures);

[[nodiscard]] QString trashCandidateFileInfoSql(
  int pairCount, const QString& cacheValidationFilter);

[[nodiscard]] QString trashCandidateGroupCountSql(
  int signatureCount, const QString& cacheValidationFilter);

}  // namespace dedup::db_internal
