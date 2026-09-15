#include "ScopeRepository.h"

#include "Diagnostics.h"
#include "PathUtils.h"
#include "ProfileStateStore.h"

#include <QtCore/QHash>
#include <QtCore/QSet>
#include <exception>
#include <memory>
#include <utility>

namespace {

ScopeRepository::Result failure(
  const dedup::OperationContext& context,
  const dedup::OperationErrorCode code,
  QString message,
  const bool retryable = true)
{
  return std::unexpected(dedup::OperationError{
    dedup::OperationErrorDomain::Scope,
    code,
    context.operationId,
    std::move(message),
    retryable,
  });
}

std::expected<dedup::ProfileConfigurationSnapshot, QString> openSnapshot(
  const QString& profileDatabasePath,
  std::unique_ptr<dedup::ProfileStateStore>* store)
{
  if (store == nullptr || profileDatabasePath.trimmed().isEmpty())
  {
    return std::unexpected(QStringLiteral("The profile-state database path is unavailable."));
  }
  auto opened = std::make_unique<dedup::ProfileStateStore>(profileDatabasePath);
  QString error;
  if (!opened->open(&error))
  {
    return std::unexpected(
      error.isEmpty() ? QStringLiteral("The profile-state database could not be opened.") : error);
  }
  auto snapshot = opened->loadSnapshot();
  if (!snapshot)
  {
    return std::unexpected(snapshot.error());
  }
  *store = std::move(opened);
  return snapshot;
}

QVector<dedup::ProfileScopeRecord> replaceScopePaths(
  const QStringList& paths, const QVector<dedup::ProfileScopeRecord>& previous)
{
  QHash<QString, bool> previousEnabled;
  previousEnabled.reserve(previous.size());
  for (const dedup::ProfileScopeRecord& record : previous)
  {
    previousEnabled.insert(dedup::normalizePathForCompare(record.path), record.enabled);
  }

  QVector<dedup::ProfileScopeRecord> records;
  records.reserve(paths.size());
  for (const QString& path : paths)
  {
    const QString key = dedup::normalizePathForCompare(path);
    records.push_back(dedup::ProfileScopeRecord{
      .path = path,
      .enabled = previousEnabled.value(key, true),
    });
  }
  return records;
}

QVector<dedup::ProfileLocatorExclusionRecord> retainConfiguredLocatorExclusions(
  const QVector<dedup::ProfileLocatorExclusionRecord>& previous,
  const QVector<dedup::ProfileScopeRecord>& excludedScopes)
{
  QSet<QString> configured;
  configured.reserve(excludedScopes.size());
  for (const dedup::ProfileScopeRecord& record : excludedScopes)
  {
    configured.insert(dedup::normalizePathForCompare(record.path));
  }

  QVector<dedup::ProfileLocatorExclusionRecord> retained;
  retained.reserve(previous.size());
  for (const dedup::ProfileLocatorExclusionRecord& record : previous)
  {
    if (configured.contains(dedup::normalizePathForCompare(record.path)))
    {
      retained.push_back(record);
    }
  }
  return retained;
}

ScopeRepository::Result saveConfigurationImpl(
  const QString& profileDatabasePath,
  const QStringList* includedPaths,
  const QStringList* excludedPaths,
  const dedup::OperationContext& context)
{
  dedup::diagnostics::OperationScope operation(context.operationId);
  if (context.cancellationRequested())
  {
    return failure(
      context,
      dedup::OperationErrorCode::Cancelled,
      QStringLiteral("Scope configuration persistence was cancelled."));
  }

  try
  {
    std::unique_ptr<dedup::ProfileStateStore> store;
    auto loaded = openSnapshot(profileDatabasePath, &store);
    if (!loaded)
    {
      return failure(context, dedup::OperationErrorCode::Unavailable, loaded.error());
    }

    dedup::ProfileConfigurationSnapshot desired = std::move(*loaded);
    if (includedPaths != nullptr)
    {
      desired.includedScopes = replaceScopePaths(*includedPaths, desired.includedScopes);
    }
    if (excludedPaths != nullptr)
    {
      desired.excludedScopes = replaceScopePaths(*excludedPaths, desired.excludedScopes);
      desired.locatorExclusions = retainConfiguredLocatorExclusions(
        desired.locatorExclusions, desired.excludedScopes);
    }

    QString error;
    if (!store->replaceConfiguration(
          desired.includedScopes,
          desired.excludedScopes,
          desired.locatorExclusions,
          &error))
    {
      return failure(
        context,
        dedup::OperationErrorCode::WriteFailed,
        error.isEmpty() ? QStringLiteral("The profile scope configuration could not be saved.")
                        : error);
    }
    qCInfo(dedup::diagnostics::database)
      << "Profile scope configuration persisted" << desired.includedScopes.size()
      << desired.excludedScopes.size();
    return {};
  }
  catch (const std::exception& error)
  {
    return failure(
      context,
      dedup::OperationErrorCode::InternalFailure,
      QString::fromUtf8(error.what()));
  }
}

ScopeRepository::Result setScopeEnabledImpl(
  const QString& profileDatabasePath,
  const QString& path,
  const bool enabled,
  const dedup::OperationContext& context,
  const dedup::ProfileScopeKind kind)
{
  dedup::diagnostics::OperationScope operation(context.operationId);
  if (context.cancellationRequested())
  {
    return failure(
      context,
      dedup::OperationErrorCode::Cancelled,
      QStringLiteral("Scope-state persistence was cancelled."));
  }
  try
  {
    dedup::ProfileStateStore store(profileDatabasePath);
    QString error;
    if (!store.open(&error))
    {
      return failure(
        context,
        dedup::OperationErrorCode::Unavailable,
        error.isEmpty() ? QStringLiteral("The profile-state database is unavailable.") : error);
    }
    if (!store.setScopeEnabled(kind, path, enabled, &error))
    {
      return failure(
        context,
        dedup::OperationErrorCode::WriteFailed,
        error.isEmpty() ? QStringLiteral("The profile scope state could not be saved.") : error);
    }
    qCInfo(dedup::diagnostics::database) << "Profile scope state persisted" << path << enabled;
    return {};
  }
  catch (const std::exception& error)
  {
    return failure(
      context,
      dedup::OperationErrorCode::InternalFailure,
      QString::fromUtf8(error.what()));
  }
}

}  // namespace

ScopeRepository::Result ScopeRepository::saveIncluded(
  const QString& profileDatabasePath,
  const QStringList& scopes,
  const dedup::OperationContext& context)
{
  return saveConfigurationImpl(profileDatabasePath, &scopes, nullptr, context);
}

ScopeRepository::Result ScopeRepository::saveExcluded(
  const QString& profileDatabasePath,
  const QStringList& scopes,
  const dedup::OperationContext& context)
{
  return saveConfigurationImpl(profileDatabasePath, nullptr, &scopes, context);
}

ScopeRepository::Result ScopeRepository::saveConfiguration(
  const QString& profileDatabasePath,
  const QStringList& scopes,
  const QStringList& excludedScopes,
  const dedup::OperationContext& context)
{
  return saveConfigurationImpl(profileDatabasePath, &scopes, &excludedScopes, context);
}

ScopeRepository::Result ScopeRepository::setIncludedEnabled(
  const QString& profileDatabasePath,
  const QString& path,
  const bool enabled,
  const dedup::OperationContext& context)
{
  return setScopeEnabledImpl(
    profileDatabasePath, path, enabled, context, dedup::ProfileScopeKind::Included);
}

ScopeRepository::Result ScopeRepository::setExcludedEnabled(
  const QString& profileDatabasePath,
  const QString& path,
  const bool enabled,
  const dedup::OperationContext& context)
{
  return setScopeEnabledImpl(
    profileDatabasePath, path, enabled, context, dedup::ProfileScopeKind::Excluded);
}
