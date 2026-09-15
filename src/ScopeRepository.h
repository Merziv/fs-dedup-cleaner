#pragma once

#include "OperationContext.h"
#include "OperationError.h"

#include <QtCore/QStringList>
#include <expected>

class ScopeRepository final
{
public:
  using Result = std::expected<void, dedup::OperationError>;

  ScopeRepository() = delete;

  [[nodiscard]] static Result saveIncluded(
    const QString& profileDatabasePath,
    const QStringList& scopes,
    const dedup::OperationContext& context);
  [[nodiscard]] static Result saveExcluded(
    const QString& profileDatabasePath,
    const QStringList& scopes,
    const dedup::OperationContext& context);
  [[nodiscard]] static Result saveConfiguration(
    const QString& profileDatabasePath,
    const QStringList& scopes,
    const QStringList& excludedScopes,
    const dedup::OperationContext& context);
  [[nodiscard]] static Result setIncludedEnabled(
    const QString& profileDatabasePath,
    const QString& path,
    bool enabled,
    const dedup::OperationContext& context);
  [[nodiscard]] static Result setExcludedEnabled(
    const QString& profileDatabasePath,
    const QString& path,
    bool enabled,
    const dedup::OperationContext& context);
};
