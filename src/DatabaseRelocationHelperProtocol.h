#pragma once

#include "DatabaseRelocationService.h"

#include <QtCore/QByteArray>
#include <QtCore/QHash>
#include <QtCore/QString>
#include <QtCore/QtTypes>
#include <cstdint>
#include <expected>
#include <optional>

namespace dedup {

inline constexpr int kDatabaseRelocationHelperProtocolVersion = 1;
inline constexpr qsizetype kDatabaseRelocationHelperMaxRequestBytes = 1024 * 1024;
inline constexpr qsizetype kDatabaseRelocationHelperMaxEventBytes = 1024 * 1024;
inline constexpr qint64 kDatabaseRelocationHelperValidationWallTimeoutMs = 15LL * 60LL * 1000LL;
inline constexpr qint64 kDatabaseRelocationHelperValidationCpuTimeoutMs = 10LL * 60LL * 1000LL;
inline constexpr qint64 kDatabaseRelocationHelperProcessMemoryBytes = 1LL * 1024LL * 1024LL * 1024LL;
inline constexpr qint64 kDatabaseRelocationHelperCpuRatePercent = 50;
inline constexpr qint64 kDatabaseRelocationHelperStartTimeoutMs = 5000;
inline constexpr qint64 kDatabaseRelocationHelperCancellationGraceMs = 250;
inline constexpr qint64 kDatabaseRelocationHelperCopyDeadlineCapMs = 8LL * 60LL * 60LL * 1000LL;
inline constexpr qint64 kDatabaseRelocationHelperCopyMinimumBytesPerSecond = 4LL * 1024LL * 1024LL;
inline constexpr qint64 kDatabaseRelocationHelperMaxDatabaseBytes =
  DatabaseRelocationService::kMaximumDatabaseBytes;
inline constexpr qint64 kDatabaseRelocationHelperMaxDatabasePages =
  DatabaseRelocationService::kMaximumDatabasePages;

enum class DatabaseRelocationHelperOperation : std::uint8_t
{
  Prepare,
  ValidatePrepared,
  ValidateExisting,
  Publish,
  InspectCandidate,
  Checkpoint,
  EstimateFreshSize,
};

enum class DatabaseRelocationHelperEventType : std::uint8_t
{
  Progress,
  Result,
};

struct DatabaseRelocationHelperResourceBudget
{
  qint64 maximumDatabaseBytes = kDatabaseRelocationHelperMaxDatabaseBytes;
  qint64 maximumDatabasePages = kDatabaseRelocationHelperMaxDatabasePages;
  qint64 validationWallTimeMs = kDatabaseRelocationHelperValidationWallTimeoutMs;
  qint64 validationCpuTimeMs = kDatabaseRelocationHelperValidationCpuTimeoutMs;
  qint64 helperMemoryBytes = kDatabaseRelocationHelperProcessMemoryBytes;
  qint64 cpuHardCapPercent = kDatabaseRelocationHelperCpuRatePercent;
  qint64 processLimit = 1;
  qint64 copyDeadlineCapMs = kDatabaseRelocationHelperCopyDeadlineCapMs;
  qint64 startTimeoutMs = kDatabaseRelocationHelperStartTimeoutMs;
  qint64 cancellationGraceMs = kDatabaseRelocationHelperCancellationGraceMs;
};

// A helper operation may be resumed from a durable relocation manifest.  The
// paths remain useful locators, but these optional identities make the helper
// reject a replacement object before it reauthorizes or publishes it.
struct DatabaseRelocationHelperIdentityAuthorization
{
  std::optional<DatabaseStoragePhysicalIdentity> sourceDatabaseIdentity;
  std::optional<DatabaseStoragePhysicalIdentity> sourceParentIdentity;
  std::optional<DatabaseStoragePhysicalIdentity> destinationParentIdentity;
  std::optional<DatabaseStoragePhysicalIdentity> temporaryDatabaseIdentity;
  std::optional<DatabaseStoragePhysicalIdentity> destinationDatabaseIdentity;
  std::optional<DatabaseStoragePhysicalIdentity> destinationGuardIdentity;
};

struct DatabaseRelocationHelperRequest
{
  DatabaseRelocationHelperOperation operation = DatabaseRelocationHelperOperation::Prepare;
  DatabaseRelocationService::PrepareMode mode =
    DatabaseRelocationService::PrepareMode::ExistingDatabaseSnapshot;
  QString sourceDatabasePath;
  QString temporaryDatabasePath;
  QString destinationDatabasePath;
  qint64 operatingReserveBytes = 5LL * 1024LL * 1024LL * 1024LL;
  qint64 estimatedSnapshotBytes = -1;
  DatabaseRelocationHelperResourceBudget resourceBudget;
  DatabaseRelocationHelperIdentityAuthorization identityAuthorization;
};

struct DatabaseRelocationHelperEvent
{
  DatabaseRelocationHelperEventType type = DatabaseRelocationHelperEventType::Result;
  bool success = false;
  bool cancelled = false;
  bool timedOut = false;
  bool resourceLimited = false;
  qint64 completedBytes = 0;
  qint64 totalBytes = 0;
  QString stage;
  QString errorMessage;
  QString exceededLimit;
  QString temporaryDatabasePath;
  QString destinationDatabasePath;
  bool candidateExists = false;
  bool candidateAcceptable = false;
  qint64 sourceBytes = 0;
  qint64 estimatedSnapshotBytes = -1;
  qint64 requiredBytes = 0;
  qint64 availableBytes = 0;
  QString sourceDatabasePath;
  QString destinationDirectory;
  QString fileSystem;
  QString warningMessage;
  int schemaVersion = 0;
  QHash<QString, qint64> rowCounts;
};

[[nodiscard]] std::expected<QByteArray, QString>
  encodeDatabaseRelocationHelperRequest(const DatabaseRelocationHelperRequest& request);
[[nodiscard]] std::expected<DatabaseRelocationHelperRequest, QString>
  decodeDatabaseRelocationHelperRequest(const QByteArray& json);
[[nodiscard]] std::expected<QByteArray, QString>
  encodeDatabaseRelocationHelperEvent(const DatabaseRelocationHelperEvent& event);
[[nodiscard]] std::expected<DatabaseRelocationHelperEvent, QString>
  decodeDatabaseRelocationHelperEvent(const QByteArray& json);

}  // namespace dedup
