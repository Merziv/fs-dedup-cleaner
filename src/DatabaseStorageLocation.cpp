#include "DatabaseStorageLocation.h"

#include "AppDataPaths.h"
#include "DatabaseRelocationService.h"
#include "FileIdentityQt.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSaveFile>
#include <QtCore/QStandardPaths>
#include <QtCore/QUuid>
#include <limits>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <winternl.h>
#endif

namespace dedup {
namespace {

// The manifest is a small control file. Refuse anything larger before it reaches Qt JSON, since the
// data could come from an attacker.
constexpr qsizetype kMaxDatabaseStorageManifestBytes = 1024 * 1024;

constexpr QLatin1StringView kDatabaseFileName("dedup_cache_safe.sqlite");
constexpr QLatin1StringView kManifestFileName("database-storage-v1.json");
constexpr quint32 kDirectoryAttribute = 0x00000010U;

QString absolutePath(const QString& path)
{
  if (path.isEmpty() || !QDir::isAbsolutePath(path))
  {
    return {};
  }
  return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

bool samePath(const QString& lhs, const QString& rhs)
{
#ifdef Q_OS_WIN
  constexpr Qt::CaseSensitivity sensitivity = Qt::CaseInsensitive;
#else
  constexpr Qt::CaseSensitivity sensitivity = Qt::CaseSensitive;
#endif
  return QDir::cleanPath(lhs).compare(QDir::cleanPath(rhs), sensitivity) == 0;
}

QString identityErrorText(const FileIdentityError& error)
{
  return QStringLiteral("physical identity inspection failed (code %1, operation %2, native %3)")
    .arg(static_cast<int>(error.code))
    .arg(static_cast<int>(error.operation))
    .arg(error.nativeError);
}

QJsonObject identityToJson(const DatabaseStoragePhysicalIdentity& identity)
{
  QJsonObject object;
  object.insert(
    QStringLiteral("volumeSerial"), QString::number(identity.volumeSerial, 16).rightJustified(16, QLatin1Char('0')));
  object.insert(QStringLiteral("fileId"), QString::fromLatin1(identity.fileId.toHex()));
  object.insert(QStringLiteral("attributes"), static_cast<qint64>(identity.attributes));
  object.insert(QStringLiteral("reparseTag"), static_cast<qint64>(identity.reparseTag));
  object.insert(QStringLiteral("directory"), identity.directory);
  return object;
}

std::expected<DatabaseStoragePhysicalIdentity, QString>
  identityFromJson(const QJsonValue& value, const QString& fieldName)
{
  if (!value.isObject())
  {
    return std::unexpected(
      QStringLiteral("The database-storage manifest has an invalid %1 identity.").arg(fieldName));
  }
  const QJsonObject object = value.toObject();
  bool volumeOk = false;
  DatabaseStoragePhysicalIdentity identity;
  identity.volumeSerial =
    object.value(QStringLiteral("volumeSerial")).toString().toULongLong(&volumeOk, 16);
  identity.fileId =
    QByteArray::fromHex(object.value(QStringLiteral("fileId")).toString().toLatin1());
  const qint64 attributes = object.value(QStringLiteral("attributes")).toInteger(-1);
  const qint64 reparseTag = object.value(QStringLiteral("reparseTag")).toInteger(-1);
  identity.directory = object.value(QStringLiteral("directory")).toBool();
  if (
    !volumeOk || attributes < 0 || attributes > std::numeric_limits<quint32>::max()
    || reparseTag < 0 || reparseTag > std::numeric_limits<quint32>::max())
  {
    return std::unexpected(
      QStringLiteral("The database-storage manifest has an invalid %1 identity.").arg(fieldName));
  }
  identity.attributes = static_cast<quint32>(attributes);
  identity.reparseTag = static_cast<quint32>(reparseTag);
  if (!identity.valid())
  {
    return std::unexpected(
      QStringLiteral("The database-storage manifest has an invalid %1 identity.").arg(fieldName));
  }
  return identity;
}

void insertOptionalIdentity(
  QJsonObject* object,
  const QString& name,
  const std::optional<DatabaseStoragePhysicalIdentity>& identity)
{
  if (identity.has_value())
  {
    object->insert(name, identityToJson(*identity));
  }
}

std::expected<std::optional<DatabaseStoragePhysicalIdentity>, QString> optionalIdentityFromJson(
  const QJsonObject& object, const QString& name)
{
  const QJsonValue value = object.value(name);
  if (value.isUndefined() || value.isNull())
  {
    return std::optional<DatabaseStoragePhysicalIdentity>{};
  }
  auto identity = identityFromJson(value, name);
  if (!identity)
  {
    return std::unexpected(identity.error());
  }
  return std::optional<DatabaseStoragePhysicalIdentity>{std::move(*identity)};
}

std::expected<void, QString> validateRecordedIdentity(
  const QString& path,
  const bool directory,
  const std::optional<DatabaseStoragePhysicalIdentity>& identity,
  const QString& role)
{
  if (!identity.has_value())
  {
    return std::unexpected(
      QStringLiteral("The pending relocation has no durable %1 identity.").arg(role));
  }
  auto valid =
    DatabaseStorageManifest::validatePhysicalIdentity(path, directory, *identity);
  if (!valid)
  {
    return std::unexpected(QStringLiteral("%1 identity validation failed for '%2': %3")
                             .arg(role, path, valid.error()));
  }
  return {};
}

std::expected<void, QString> validateRelocationParents(const PendingDatabaseRelocation& pending)
{
  if (pending.sourceParentIdentity.has_value())
  {
    auto sourceParent = validateRecordedIdentity(
      QFileInfo(pending.sourceDatabasePath).absolutePath(),
      true,
      pending.sourceParentIdentity,
      QStringLiteral("source parent"));
    if (!sourceParent)
    {
      return sourceParent;
    }
  }
  else if (pending.sourceDatabaseIdentity.has_value())
  {
    return std::unexpected(
      QStringLiteral("The pending relocation has no durable source parent identity."));
  }
  return validateRecordedIdentity(
    QFileInfo(pending.destinationDatabasePath).absolutePath(),
    true,
    pending.destinationParentIdentity,
    QStringLiteral("destination parent"));
}

std::expected<void, QString> validateRecordedSource(const PendingDatabaseRelocation& pending)
{
  if (!pending.sourceDatabaseIdentity.has_value())
  {
    // The old custom volume may be unavailable during use-existing recovery. Then there is no
    // source object to bind.
    return {};
  }
  return validateRecordedIdentity(
    pending.sourceDatabasePath,
    false,
    pending.sourceDatabaseIdentity,
    QStringLiteral("source database"));
}

std::expected<void, QString> validatePublishedDestination(
  const PendingDatabaseRelocation& pending)
{
  return validateRecordedIdentity(
    pending.destinationDatabasePath,
    false,
    pending.publishedDatabaseIdentity,
    QStringLiteral("published destination"));
}

QString relocationPhaseName(const DatabaseRelocationPhase phase)
{
  switch (phase)
  {
    case DatabaseRelocationPhase::Copying:
      return QStringLiteral("copying");
    case DatabaseRelocationPhase::CopyReady:
      return QStringLiteral("copy-ready");
    case DatabaseRelocationPhase::DestinationPublished:
      return QStringLiteral("destination-published");
    case DatabaseRelocationPhase::DestinationActivated:
      return QStringLiteral("destination-activated");
    case DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure:
      return QStringLiteral("source-reactivated-after-activation-failure");
  }
  return {};
}

QString relocationIntentName(const DatabaseRelocationIntent intent)
{
  switch (intent)
  {
    case DatabaseRelocationIntent::Migrate:
      return QStringLiteral("migrate");
    case DatabaseRelocationIntent::Fresh:
      return QStringLiteral("fresh");
    case DatabaseRelocationIntent::UseExisting:
      return QStringLiteral("use-existing");
  }
  return {};
}

std::optional<DatabaseRelocationIntent> parseRelocationIntent(const QString& value)
{
  if (value == QStringLiteral("migrate"))
  {
    return DatabaseRelocationIntent::Migrate;
  }
  if (value == QStringLiteral("fresh"))
  {
    return DatabaseRelocationIntent::Fresh;
  }
  if (value == QStringLiteral("use-existing"))
  {
    return DatabaseRelocationIntent::UseExisting;
  }
  return std::nullopt;
}

std::optional<DatabaseRelocationPhase> parseRelocationPhase(const QString& value)
{
  if (value == QStringLiteral("copying"))
  {
    return DatabaseRelocationPhase::Copying;
  }
  if (value == QStringLiteral("copy-ready"))
  {
    return DatabaseRelocationPhase::CopyReady;
  }
  if (value == QStringLiteral("destination-published"))
  {
    return DatabaseRelocationPhase::DestinationPublished;
  }
  if (value == QStringLiteral("destination-activated"))
  {
    return DatabaseRelocationPhase::DestinationActivated;
  }
  if (value == QStringLiteral("source-reactivated-after-activation-failure"))
  {
    return DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure;
  }
  return std::nullopt;
}

DatabaseRelocationRecoveryAction recoveryActionForPhase(const DatabaseRelocationPhase phase)
{
  switch (phase)
  {
    case DatabaseRelocationPhase::Copying:
      return DatabaseRelocationRecoveryAction::RemoveIncompleteTemporaryAndRetry;
    case DatabaseRelocationPhase::CopyReady:
      return DatabaseRelocationRecoveryAction::ResumeDestinationPublication;
    case DatabaseRelocationPhase::DestinationPublished:
      return DatabaseRelocationRecoveryAction::ResumeDestinationActivation;
    case DatabaseRelocationPhase::DestinationActivated:
      return DatabaseRelocationRecoveryAction::FinishSourceCleanup;
    case DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure:
      return DatabaseRelocationRecoveryAction::ResolveDestinationActivationFailure;
  }
  return DatabaseRelocationRecoveryAction::None;
}

std::expected<void, QString>
  validatePending(const PendingDatabaseRelocation& pending, const QString& activeDatabasePath)
{
  const QString source = absolutePath(pending.sourceDatabasePath);
  const QString destination = absolutePath(pending.destinationDatabasePath);
  const QString temporary = absolutePath(pending.temporaryDatabasePath);
  if (
    pending.operationId.trimmed().isEmpty() || source.isEmpty()
    || destination.isEmpty() || temporary.isEmpty() || samePath(source, destination)
    || samePath(temporary, destination)
    || !samePath(QFileInfo(temporary).absolutePath(), QFileInfo(destination).absolutePath()))
  {
    return std::unexpected(QStringLiteral("The pending database relocation record is invalid."));
  }
  if (pending.intentRecorded)
  {
    const QString expectedTemporary =
      destination + QStringLiteral(".relocation-%1.tmp").arg(pending.operationId);
    if (
      !samePath(temporary, expectedTemporary)
      || ((pending.intent == DatabaseRelocationIntent::UseExisting)
            != pending.destinationExistedAtStart && !pending.destinationGuardIdentity)
      || (pending.destinationGuardIdentity
          && (!pending.destinationExistedAtStart
              || pending.intent == DatabaseRelocationIntent::UseExisting
              || !pending.destinationGuardIdentity->valid())))
    {
      return std::unexpected(
        QStringLiteral("The pending database relocation ownership record is invalid."));
    }
  }
  const QString expectedActive =
    pending.phase == DatabaseRelocationPhase::DestinationActivated ? destination : source;
  if (!samePath(activeDatabasePath, expectedActive))
  {
    return std::unexpected(
      QStringLiteral("The active database path conflicts with the pending relocation phase."));
  }
  // Every pending record gets its physical identities when it is created. Without them it cannot be
  // advanced or recovered safely.
  if (!pending.destinationParentIdentity.has_value())
  {
    return std::unexpected(
      QStringLiteral("The pending relocation identity record is incomplete."));
  }
  if (
    pending.phase != DatabaseRelocationPhase::Copying
    && !pending.preparedDatabaseIdentity.has_value())
  {
    return std::unexpected(
      QStringLiteral("The pending relocation has no prepared database identity."));
  }
  if (
    (pending.phase == DatabaseRelocationPhase::DestinationPublished
     || pending.phase == DatabaseRelocationPhase::DestinationActivated
     || pending.phase == DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure)
    && !pending.publishedDatabaseIdentity.has_value())
  {
    return std::unexpected(
      QStringLiteral("The pending relocation has no published database identity."));
  }
  return {};
}

QJsonObject pendingToJson(const PendingDatabaseRelocation& pending)
{
  QJsonObject object;
  object.insert(QStringLiteral("operationId"), pending.operationId);
  object.insert(QStringLiteral("sourceDatabasePath"), absolutePath(pending.sourceDatabasePath));
  object.insert(
    QStringLiteral("destinationDatabasePath"), absolutePath(pending.destinationDatabasePath));
  object.insert(
    QStringLiteral("temporaryDatabasePath"), absolutePath(pending.temporaryDatabasePath));
  object.insert(QStringLiteral("phase"), relocationPhaseName(pending.phase));
  if (pending.intentRecorded)
  {
    object.insert(QStringLiteral("intent"), relocationIntentName(pending.intent));
  }
  object.insert(QStringLiteral("destinationExistedAtStart"), pending.destinationExistedAtStart);
  insertOptionalIdentity(
    &object, QStringLiteral("sourceDatabaseIdentity"), pending.sourceDatabaseIdentity);
  insertOptionalIdentity(&object, QStringLiteral("sourceParentIdentity"), pending.sourceParentIdentity);
  insertOptionalIdentity(
    &object, QStringLiteral("destinationParentIdentity"), pending.destinationParentIdentity);
  insertOptionalIdentity(
    &object, QStringLiteral("preparedDatabaseIdentity"), pending.preparedDatabaseIdentity);
  insertOptionalIdentity(
    &object, QStringLiteral("publishedDatabaseIdentity"), pending.publishedDatabaseIdentity);
  insertOptionalIdentity(
    &object, QStringLiteral("destinationGuardIdentity"), pending.destinationGuardIdentity);
  return object;
}

std::expected<PendingDatabaseRelocation, QString>
  pendingFromJson(const QJsonObject& object, const QString& activeDatabasePath)
{
  PendingDatabaseRelocation pending;
  pending.operationId = object.value(QStringLiteral("operationId")).toString();
  pending.sourceDatabasePath =
    absolutePath(object.value(QStringLiteral("sourceDatabasePath")).toString());
  pending.destinationDatabasePath =
    absolutePath(object.value(QStringLiteral("destinationDatabasePath")).toString());
  pending.temporaryDatabasePath =
    absolutePath(object.value(QStringLiteral("temporaryDatabasePath")).toString());
  const std::optional<DatabaseRelocationPhase> phase =
    parseRelocationPhase(object.value(QStringLiteral("phase")).toString());
  if (!phase.has_value())
  {
    return std::unexpected(
      QStringLiteral("The database storage manifest has an unknown relocation phase."));
  }
  pending.phase = *phase;
  const QJsonValue intentValue = object.value(QStringLiteral("intent"));
  if (!intentValue.isUndefined() && !intentValue.isNull())
  {
    const std::optional<DatabaseRelocationIntent> intent =
      parseRelocationIntent(intentValue.toString());
    if (!intent.has_value())
    {
      return std::unexpected(
        QStringLiteral("The database storage manifest has an unknown relocation intent."));
    }
    pending.intent = *intent;
    pending.intentRecorded = true;
  }
  pending.destinationExistedAtStart =
    object.value(QStringLiteral("destinationExistedAtStart")).toBool(false);
  auto sourceIdentity =
    optionalIdentityFromJson(object, QStringLiteral("sourceDatabaseIdentity"));
  auto sourceParentIdentity =
    optionalIdentityFromJson(object, QStringLiteral("sourceParentIdentity"));
  auto destinationParentIdentity =
    optionalIdentityFromJson(object, QStringLiteral("destinationParentIdentity"));
  auto preparedIdentity =
    optionalIdentityFromJson(object, QStringLiteral("preparedDatabaseIdentity"));
  auto publishedIdentity =
    optionalIdentityFromJson(object, QStringLiteral("publishedDatabaseIdentity"));
  auto guardIdentity = optionalIdentityFromJson(object, QStringLiteral("destinationGuardIdentity"));
  if (!guardIdentity) return std::unexpected(guardIdentity.error());
  if (
    !sourceIdentity || !sourceParentIdentity || !destinationParentIdentity || !preparedIdentity
    || !publishedIdentity)
  {
    return std::unexpected(
      !sourceIdentity             ? sourceIdentity.error()
      : !sourceParentIdentity     ? sourceParentIdentity.error()
      : !destinationParentIdentity ? destinationParentIdentity.error()
      : !preparedIdentity         ? preparedIdentity.error()
                                  : publishedIdentity.error());
  }
  pending.sourceDatabaseIdentity = std::move(*sourceIdentity);
  pending.sourceParentIdentity = std::move(*sourceParentIdentity);
  pending.destinationParentIdentity = std::move(*destinationParentIdentity);
  pending.preparedDatabaseIdentity = std::move(*preparedIdentity);
  pending.publishedDatabaseIdentity = std::move(*publishedIdentity);
  pending.destinationGuardIdentity = std::move(*guardIdentity);
  const auto valid = validatePending(pending, activeDatabasePath);
  if (!valid)
  {
    return std::unexpected(valid.error());
  }
  return pending;
}

#ifdef Q_OS_WIN
std::expected<void, QString> publishWindowsManifest(
  const QString& manifestPath, const QByteArray& encoded)
{
  if (encoded.size() > kMaxDatabaseStorageManifestBytes)
    return std::unexpected(QStringLiteral("The database-storage manifest exceeds its bounded size limit."));
  using SetInformationFile = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
  using StatusToDosError = ULONG(WINAPI*)(NTSTATUS);
  const HMODULE nativeModule = GetModuleHandleW(L"ntdll.dll");
  const auto setInformation = reinterpret_cast<SetInformationFile>(
    GetProcAddress(nativeModule, "NtSetInformationFile"));
  const auto statusToDosError = reinterpret_cast<StatusToDosError>(
    GetProcAddress(nativeModule, "RtlNtStatusToDosError"));
  if (setInformation == nullptr || statusToDosError == nullptr)
    return std::unexpected(QStringLiteral("Native atomic manifest publication is unavailable."));

  const QFileInfo manifestInfo(manifestPath);
  const QString leaf = manifestInfo.fileName();
  auto parent = inspectPhysicalDirectoryForNamespaceLease(nativePath(manifestInfo.absolutePath()));
  if (!parent)
    return std::unexpected(QStringLiteral("Cannot retain the manifest parent: %1")
      .arg(identityErrorText(parent.error())));
  const QString temporaryLeaf = QStringLiteral(".%1.%2.tmp")
    .arg(leaf, QUuid::createUuid().toString(QUuid::Id128));
  auto temporary = createPhysicalChildForMutation(
    *parent, nativePath(temporaryLeaf), FileContentLeaseMode::NoWriteSharingForMutation);
  if (!temporary)
    return std::unexpected(QStringLiteral("Cannot create the owned manifest temporary: %1")
      .arg(identityErrorText(temporary.error())));
  const auto fail = [&](QString error) -> std::expected<void, QString> {
    const auto removed = removePhysicalFileByHandle(std::move(*temporary));
    if (!removed)
      error += QStringLiteral(" The owned temporary was retained at '%1': %2")
        .arg(QDir(manifestInfo.absolutePath()).filePath(temporaryLeaf), identityErrorText(removed.error()));
    return std::unexpected(std::move(error));
  };
  const HANDLE handle = reinterpret_cast<HANDLE>(temporary->handle.get());
  qsizetype written = 0;
  while (written < encoded.size())
  {
    DWORD bytesWritten = 0;
    if (!WriteFile(handle, encoded.constData() + written,
          static_cast<DWORD>(encoded.size() - written), &bytesWritten, nullptr)
        || bytesWritten == 0)
      return fail(QStringLiteral("Cannot write the database-storage manifest (native %1).")
        .arg(GetLastError()));
    written += static_cast<qsizetype>(bytesWritten);
  }
  if (!FlushFileBuffers(handle))
    return fail(QStringLiteral("Cannot flush the database-storage manifest (native %1).")
      .arg(GetLastError()));
  auto currentParent = inspectPhysicalDirectoryForNamespaceLease(nativePath(manifestInfo.absolutePath()));
  if (!currentParent || !samePhysicalFile(parent->identity, currentParent->identity)
      || temporary->ancestorIdentities.empty()
      || !samePhysicalFile(parent->identity, temporary->ancestorIdentities.back())
      || !refreshPhysicalFileHandle(*temporary))
    return fail(QStringLiteral("The retained manifest parent or temporary identity changed."));

  // With a full destination path Windows reopens the parent with WRITE_DATA, which conflicts with
  // the active database's namespace lease. A plain file name with a null RootDirectory replaces
  // atomically within the parent of this temporary. Only the manifest does this. Other moves still
  // refuse to replace.
  const std::wstring destinationLeaf = leaf.toStdWString();
  const auto nameBytes = destinationLeaf.size() * sizeof(wchar_t);
  std::vector<std::byte> renameBuffer(offsetof(FILE_RENAME_INFO, FileName) + nameBytes);
  auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(renameBuffer.data());
  rename->ReplaceIfExists = TRUE;
  rename->RootDirectory = nullptr;
  rename->FileNameLength = static_cast<DWORD>(nameBytes);
  std::memcpy(rename->FileName, destinationLeaf.data(), nameBytes);
  IO_STATUS_BLOCK ioStatus{};
  const NTSTATUS status = setInformation(handle, &ioStatus, rename,
    static_cast<ULONG>(renameBuffer.size()), static_cast<FILE_INFORMATION_CLASS>(10));
  if (status < 0)
    return fail(QStringLiteral("Cannot atomically publish the database-storage manifest (native %1).")
      .arg(statusToDosError(status)));
  // The handle is now the published manifest, so never run the temporary cleanup after this point.
  return {};
}
#endif

std::expected<void, QString> writeManifest(const DatabaseStorageLocation& location)
{
  const QString manifestDirectory = QFileInfo(location.manifestPath).absolutePath();
  if (
    manifestDirectory.isEmpty()
    || (!QFileInfo::exists(manifestDirectory) && !QDir().mkpath(manifestDirectory))
    || !QFileInfo(manifestDirectory).isDir())
  {
    return std::unexpected(
      QStringLiteral("The fixed database-storage manifest directory is unavailable."));
  }

  QJsonObject object;
  object.insert(QStringLiteral("version"), kDatabaseStorageManifestVersion);
  object.insert(QStringLiteral("activeDatabasePath"), absolutePath(location.databasePath));
  if (!location.inactiveBackupDatabasePath.isEmpty())
  {
    object.insert(
      QStringLiteral("inactiveBackupDatabasePath"),
      absolutePath(location.inactiveBackupDatabasePath));
  }
  if (location.pendingRelocation.has_value())
  {
    object.insert(QStringLiteral("pendingRelocation"), pendingToJson(*location.pendingRelocation));
  }

  const QByteArray encoded = QJsonDocument(object).toJson(QJsonDocument::Compact);
#ifdef Q_OS_WIN
  return publishWindowsManifest(location.manifestPath, encoded);
#else
  QSaveFile file(location.manifestPath);
  file.setDirectWriteFallback(false);
  if (!file.open(QIODevice::WriteOnly))
  {
    return std::unexpected(
      QStringLiteral("Cannot open the database-storage manifest for atomic update: %1")
        .arg(file.errorString()));
  }
  if (file.write(encoded) != encoded.size())
  {
    file.cancelWriting();
    return std::unexpected(
      QStringLiteral("Cannot write the database-storage manifest: %1").arg(file.errorString()));
  }
  if (!file.commit())
  {
    return std::unexpected(
      QStringLiteral("Cannot atomically publish the database-storage manifest: %1")
        .arg(file.errorString()));
  }
  return {};
#endif
}

std::expected<DatabaseStorageLocation, QString> readManifest(
  const DatabaseStorageRoots& roots,
  const QString& manifestPath,
  const QString& defaultDatabasePath,
  const QString& roamingDatabasePath)
{
  QByteArray encoded;
#ifdef Q_OS_WIN
  {
    // QFile on Windows does not share deletion, so a concurrent reader would block QSaveFile from
    // replacing the manifest.
    auto file = inspectPhysicalFile(nativePath(manifestPath), {}, FileContentLeaseMode::NoWriteSharing);
    if (!file)
      return std::unexpected(QStringLiteral("Cannot read the database-storage manifest: %1")
        .arg(identityErrorText(file.error())));
    if (file->identity.sizeBytes > kMaxDatabaseStorageManifestBytes)
      return std::unexpected(QStringLiteral("The database-storage manifest exceeds its bounded size limit."));
    encoded.resize(static_cast<qsizetype>(file->identity.sizeBytes) + 1);
    qsizetype used = 0;
    while (used < encoded.size())
    {
      auto read = readPhysicalFileHandle(*file, std::span<std::byte>(
        reinterpret_cast<std::byte*>(encoded.data() + used),
        static_cast<std::size_t>(encoded.size() - used)));
      if (!read)
        return std::unexpected(QStringLiteral("Cannot read the database-storage manifest: %1")
          .arg(identityErrorText(read.error())));
      if (*read == 0) break;
      used += static_cast<qsizetype>(*read);
    }
    encoded.resize(used);
  }
#else
  QFile file(manifestPath);
  if (!file.open(QIODevice::ReadOnly))
  {
    return std::unexpected(
      QStringLiteral("Cannot read the database-storage manifest: %1").arg(file.errorString()));
  }
  encoded = file.read(kMaxDatabaseStorageManifestBytes + 1);
  if (encoded.size() > kMaxDatabaseStorageManifestBytes || !file.atEnd())
  {
    return std::unexpected(
      QStringLiteral("The database-storage manifest exceeds its bounded size limit."));
  }
  file.close();
#endif
  if (encoded.size() > kMaxDatabaseStorageManifestBytes)
    return std::unexpected(QStringLiteral("The database-storage manifest exceeds its bounded size limit."));
  QJsonParseError parseError;
  const QJsonDocument document = QJsonDocument::fromJson(encoded, &parseError);
  if (parseError.error != QJsonParseError::NoError || !document.isObject())
  {
    return std::unexpected(QStringLiteral("The database-storage manifest is not valid JSON."));
  }
  const QJsonObject object = document.object();
  if (object.value(QStringLiteral("version")).toInt(-1) != kDatabaseStorageManifestVersion)
  {
    return std::unexpected(QStringLiteral("The database-storage manifest version is unsupported."));
  }

  DatabaseStorageLocation location;
  location.databasePath =
    absolutePath(object.value(QStringLiteral("activeDatabasePath")).toString());
  const QString inactiveBackupText =
    object.value(QStringLiteral("inactiveBackupDatabasePath")).toString();
  location.inactiveBackupDatabasePath =
    inactiveBackupText.isEmpty() ? QString() : absolutePath(inactiveBackupText);
  location.defaultDatabasePath = defaultDatabasePath;
  location.roamingDatabasePath = roamingDatabasePath;
  location.manifestPath = manifestPath;
  location.roamingAppDataDirectory = roots.roamingAppDataDirectory;
  location.localAppDataDirectory = roots.localAppDataDirectory;
  if (
    location.databasePath.isEmpty()
    || (!inactiveBackupText.isEmpty() && location.inactiveBackupDatabasePath.isEmpty()))
  {
    return std::unexpected(
      QStringLiteral("The database-storage manifest contains an invalid active path."));
  }

  const QJsonValue pendingValue = object.value(QStringLiteral("pendingRelocation"));
  if (!pendingValue.isUndefined() && !pendingValue.isNull())
  {
    if (!pendingValue.isObject())
    {
      return std::unexpected(
        QStringLiteral("The database-storage manifest has an invalid pending operation."));
    }
    auto pending = pendingFromJson(pendingValue.toObject(), location.databasePath);
    if (!pending)
    {
      return std::unexpected(pending.error());
    }
    if (pending->destinationGuardIdentity
        && !samePath(pending->destinationDatabasePath, location.defaultDatabasePath)
        && !samePath(pending->destinationDatabasePath, location.roamingDatabasePath))
      return std::unexpected(QStringLiteral("The retained guard is outside a canonical database location."));
    location.pendingRecoveryAction = recoveryActionForPhase(pending->phase);
    location.pendingRelocation = std::move(*pending);
  }
  location.footprintBytes = DatabaseStorageManifest::databaseFootprintBytes(location.databasePath);
  return location;
}

DatabaseStorageRoots normalizedRoots(DatabaseStorageRoots roots)
{
  if (roots.roamingAppDataDirectory.isEmpty() || roots.localAppDataDirectory.isEmpty())
  {
    roots = DatabaseStorageManifest::systemRoots();
  }
  roots.roamingAppDataDirectory = absolutePath(roots.roamingAppDataDirectory);
  roots.localAppDataDirectory = absolutePath(roots.localAppDataDirectory);
  return roots;
}

std::expected<DatabaseStorageLocation, QString> refresh(const DatabaseStorageLocation& location)
{
  return DatabaseStorageManifest::resolve(
    {location.roamingAppDataDirectory, location.localAppDataDirectory});
}

}  // namespace

bool DatabaseStoragePhysicalIdentity::valid() const noexcept
{
  return fileId.size() == static_cast<qsizetype>(FileId128{}.size())
         && !isReparsePoint(attributes) && reparseTag == kNoReparseTag;
}

bool DatabaseStoragePhysicalIdentity::sameObject(
  const DatabaseStoragePhysicalIdentity& other) const noexcept
{
  return valid() && other.valid() && volumeSerial == other.volumeSerial && fileId == other.fileId
         && directory == other.directory && attributes == other.attributes
         && reparseTag == other.reparseTag;
}

DatabaseStorageRoots DatabaseStorageManifest::systemRoots()
{
  return {
    appDataLocation(QStandardPaths::AppDataLocation),
    appDataLocation(QStandardPaths::AppLocalDataLocation)};
}

std::expected<DatabaseStorageLocation, QString>
  DatabaseStorageManifest::resolve(DatabaseStorageRoots roots)
{
  roots = normalizedRoots(std::move(roots));
  if (roots.roamingAppDataDirectory.isEmpty() || roots.localAppDataDirectory.isEmpty())
  {
    return std::unexpected(
      QStringLiteral("Qt did not provide valid database-storage directories."));
  }

  const QString defaultDatabasePath = QDir(roots.localAppDataDirectory).filePath(kDatabaseFileName);
  const QString roamingDatabasePath =
    QDir(roots.roamingAppDataDirectory).filePath(kDatabaseFileName);
  const QString manifestPath = QDir(roots.localAppDataDirectory).filePath(kManifestFileName);

  if (QFileInfo::exists(manifestPath))
  {
    return readManifest(roots, manifestPath, defaultDatabasePath, roamingDatabasePath);
  }

  DatabaseStorageLocation location;
  location.defaultDatabasePath = defaultDatabasePath;
  location.roamingDatabasePath = roamingDatabasePath;
  location.manifestPath = manifestPath;
  location.roamingAppDataDirectory = roots.roamingAppDataDirectory;
  location.localAppDataDirectory = roots.localAppDataDirectory;
  // Without a manifest the cache starts in Local AppData. Roaming is still a selectable location,
  // so do not silently abandon a cache found there with its Recycle Bin recovery journal.
  for (const QString& suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-journal")})
  {
    if (QFileInfo::exists(roamingDatabasePath + suffix))
    {
      return std::unexpected(QStringLiteral(
        "A database exists in Roaming AppData, but no storage manifest selects it. "
        "Choose the intended database explicitly; it was not opened."));
    }
  }
  location.databasePath = defaultDatabasePath;
  location.footprintBytes = databaseFootprintBytes(location.databasePath);
  const auto written = writeManifest(location);
  if (!written)
  {
    return std::unexpected(written.error());
  }
  return location;
}

std::expected<DatabaseStorageLocation, QString>
  DatabaseStorageManifest::selectActiveForRecovery(
    const QString& databasePath, DatabaseStorageRoots roots)
{
  roots = normalizedRoots(std::move(roots));
  const QString selectedPath = absolutePath(databasePath);
  if (
    roots.roamingAppDataDirectory.isEmpty() || roots.localAppDataDirectory.isEmpty()
    || selectedPath.isEmpty() || QFileInfo(selectedPath).fileName() != kDatabaseFileName
    || !QFileInfo(QFileInfo(selectedPath).absolutePath()).isDir())
  {
    return std::unexpected(
      QStringLiteral("The explicitly selected database recovery path is invalid."));
  }
  DatabaseStorageLocation location;
  location.databasePath = selectedPath;
  location.defaultDatabasePath =
    QDir(roots.localAppDataDirectory).filePath(kDatabaseFileName);
  location.roamingDatabasePath =
    QDir(roots.roamingAppDataDirectory).filePath(kDatabaseFileName);
  location.manifestPath =
    QDir(roots.localAppDataDirectory).filePath(kManifestFileName);
  location.roamingAppDataDirectory = roots.roamingAppDataDirectory;
  location.localAppDataDirectory = roots.localAppDataDirectory;
  location.footprintBytes = databaseFootprintBytes(location.databasePath);
  const auto written = writeManifest(location);
  if (!written)
  {
    return std::unexpected(written.error());
  }
  return location;
}

std::expected<DatabaseStorageLocation, QString> DatabaseStorageManifest::beginRelocation(
  const DatabaseStorageLocation& location, PendingDatabaseRelocation pending)
{
  auto current = refresh(location);
  if (!current)
  {
    return current;
  }
  if (current->pendingRelocation.has_value())
  {
    return std::unexpected(QStringLiteral("A database relocation operation is already pending."));
  }
  pending.phase = DatabaseRelocationPhase::Copying;
  pending.sourceDatabasePath = absolutePath(pending.sourceDatabasePath);
  pending.destinationDatabasePath = absolutePath(pending.destinationDatabasePath);
  pending.temporaryDatabasePath = absolutePath(pending.temporaryDatabasePath);
  if (pending.destinationGuardIdentity
      && !samePath(pending.destinationDatabasePath, current->defaultDatabasePath)
      && !samePath(pending.destinationDatabasePath, current->roamingDatabasePath))
    return std::unexpected(QStringLiteral("Only an inactive canonical compatibility guard may be restored."));
  const QString sourceParentPath = QFileInfo(pending.sourceDatabasePath).absolutePath();
  if (QFileInfo(sourceParentPath).isDir())
  {
    auto sourceParent = capturePhysicalIdentity(sourceParentPath, true);
    if (!sourceParent)
    {
      return std::unexpected(
        QStringLiteral("Cannot bind the source database parent: %1").arg(sourceParent.error()));
    }
    pending.sourceParentIdentity = std::move(*sourceParent);
  }
  auto destinationParent = capturePhysicalIdentity(
    QFileInfo(pending.destinationDatabasePath).absolutePath(), true);
  if (!destinationParent)
  {
    return std::unexpected(
      QStringLiteral("Cannot bind the destination database parent: %1")
        .arg(destinationParent.error()));
  }
  pending.destinationParentIdentity = std::move(*destinationParent);
  if (QFileInfo::exists(pending.sourceDatabasePath))
  {
    auto sourceIdentity = capturePhysicalIdentity(pending.sourceDatabasePath, false);
    if (!sourceIdentity)
    {
      return std::unexpected(
        QStringLiteral("Cannot bind the source database: %1").arg(sourceIdentity.error()));
    }
    pending.sourceDatabaseIdentity = std::move(*sourceIdentity);
  }
  pending.destinationExistedAtStart = QFileInfo::exists(pending.destinationDatabasePath);
  if (pending.destinationExistedAtStart)
  {
    auto destinationIdentity = capturePhysicalIdentity(pending.destinationDatabasePath, false);
    if (!destinationIdentity)
    {
      return std::unexpected(
        QStringLiteral("Cannot bind the selected existing database: %1")
          .arg(destinationIdentity.error()));
    }
    if (
      pending.sourceDatabaseIdentity.has_value()
      && destinationIdentity->sameObject(*pending.sourceDatabaseIdentity))
    {
      return std::unexpected(QStringLiteral(
        "The selected destination is a physical alias of the active source database."));
    }
    if (pending.destinationGuardIdentity)
    {
      if (!destinationIdentity->sameObject(*pending.destinationGuardIdentity))
        return std::unexpected(QStringLiteral("The canonical compatibility guard changed."));
      if (QFileInfo::exists(pending.temporaryDatabasePath)
          || QFileInfo::exists(pending.temporaryDatabasePath + QStringLiteral(".guard")))
        return std::unexpected(QStringLiteral("The recorded restore artifacts already exist."));
    }
    else pending.preparedDatabaseIdentity = std::move(*destinationIdentity);
  }
  else if (QFileInfo::exists(pending.temporaryDatabasePath))
  {
    return std::unexpected(
      QStringLiteral("The recorded relocation temporary path already exists."));
  }
  const auto valid = validatePending(pending, current->databasePath);
  if (!valid)
  {
    return std::unexpected(valid.error());
  }
  current->pendingRelocation = std::move(pending);
  current->pendingRecoveryAction =
    DatabaseRelocationRecoveryAction::RemoveIncompleteTemporaryAndRetry;
  const auto written = writeManifest(*current);
  if (!written)
  {
    return std::unexpected(written.error());
  }
  return current;
}

std::expected<DatabaseStorageLocation, QString> DatabaseStorageManifest::markCopyReady(
  const DatabaseStorageLocation& location, const QString& operationId)
{
  auto current = refresh(location);
  if (!current)
  {
    return current;
  }
  if (
    !current->pendingRelocation.has_value()
    || current->pendingRelocation->operationId != operationId
    || current->pendingRelocation->phase != DatabaseRelocationPhase::Copying)
  {
    return std::unexpected(
      QStringLiteral("The pending database relocation cannot mark its copy ready."));
  }
  auto parents = validateRelocationParents(*current->pendingRelocation);
  if (!parents)
  {
    return std::unexpected(parents.error());
  }
  auto source = validateRecordedSource(*current->pendingRelocation);
  if (!source)
  {
    return std::unexpected(source.error());
  }
  if (current->pendingRelocation->destinationExistedAtStart
      && !current->pendingRelocation->destinationGuardIdentity)
  {
    auto destination = validateRecordedIdentity(
      current->pendingRelocation->destinationDatabasePath,
      false,
      current->pendingRelocation->preparedDatabaseIdentity,
      QStringLiteral("selected existing database"));
    if (!destination)
    {
      return std::unexpected(destination.error());
    }
  }
  else
  {
    auto prepared =
      capturePhysicalIdentity(current->pendingRelocation->temporaryDatabasePath, false);
    if (!prepared)
    {
      return std::unexpected(
        QStringLiteral("Cannot bind the prepared database: %1").arg(prepared.error()));
    }
    if (
      current->pendingRelocation->sourceDatabaseIdentity.has_value()
      && prepared->sameObject(*current->pendingRelocation->sourceDatabaseIdentity))
    {
      return std::unexpected(
        QStringLiteral("The prepared database is a physical alias of the source database."));
    }
    current->pendingRelocation->preparedDatabaseIdentity = std::move(*prepared);
  }
  current->pendingRelocation->phase = DatabaseRelocationPhase::CopyReady;
  current->pendingRecoveryAction = DatabaseRelocationRecoveryAction::ResumeDestinationPublication;
  const auto written = writeManifest(*current);
  if (!written)
  {
    return std::unexpected(written.error());
  }
  return current;
}

std::expected<DatabaseStorageLocation, QString> DatabaseStorageManifest::markDestinationPublished(
  const DatabaseStorageLocation& location, const QString& operationId)
{
  auto current = refresh(location);
  if (!current)
  {
    return current;
  }
  if (
    !current->pendingRelocation.has_value()
    || current->pendingRelocation->operationId != operationId
    || current->pendingRelocation->phase != DatabaseRelocationPhase::CopyReady)
  {
    return std::unexpected(
      QStringLiteral("The pending database relocation cannot enter the published phase."));
  }
  auto parents = validateRelocationParents(*current->pendingRelocation);
  if (!parents)
  {
    return std::unexpected(parents.error());
  }
  auto source = validateRecordedSource(*current->pendingRelocation);
  if (!source)
  {
    return std::unexpected(source.error());
  }
  auto published =
    capturePhysicalIdentity(current->pendingRelocation->destinationDatabasePath, false);
  if (!published)
  {
    return std::unexpected(
      QStringLiteral("Cannot bind the published database: %1").arg(published.error()));
  }
  if (
    !current->pendingRelocation->preparedDatabaseIdentity.has_value()
    || !published->sameObject(*current->pendingRelocation->preparedDatabaseIdentity))
  {
    return std::unexpected(QStringLiteral(
      "The published destination is not the physically validated prepared database."));
  }
  current->pendingRelocation->publishedDatabaseIdentity = std::move(*published);
  current->pendingRelocation->phase = DatabaseRelocationPhase::DestinationPublished;
  current->pendingRecoveryAction = DatabaseRelocationRecoveryAction::ResumeDestinationActivation;
  const auto written = writeManifest(*current);
  if (!written)
  {
    return std::unexpected(written.error());
  }
  return current;
}

std::expected<DatabaseStorageLocation, QString> DatabaseStorageManifest::activateDestination(
  const DatabaseStorageLocation& location, const QString& operationId)
{
  auto current = refresh(location);
  if (!current)
  {
    return current;
  }
  if (
    !current->pendingRelocation.has_value()
    || current->pendingRelocation->operationId != operationId
    || (current->pendingRelocation->phase != DatabaseRelocationPhase::DestinationPublished
        && current->pendingRelocation->phase
             != DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure))
  {
    return std::unexpected(
      QStringLiteral("The pending database relocation cannot activate its destination."));
  }
  auto parents = validateRelocationParents(*current->pendingRelocation);
  if (!parents)
  {
    return std::unexpected(parents.error());
  }
  auto destination = validatePublishedDestination(*current->pendingRelocation);
  if (!destination)
  {
    return std::unexpected(destination.error());
  }
  auto source = validateRecordedSource(*current->pendingRelocation);
  if (!source)
  {
    return std::unexpected(source.error());
  }
  current->pendingRelocation->phase = DatabaseRelocationPhase::DestinationActivated;
  current->databasePath = current->pendingRelocation->destinationDatabasePath;
  if (
    !current->pendingRelocation->intentRecorded
    || current->pendingRelocation->intent == DatabaseRelocationIntent::UseExisting)
  {
    current->inactiveBackupDatabasePath = current->pendingRelocation->sourceDatabasePath;
  }
  else
  {
    current->inactiveBackupDatabasePath.clear();
  }
  current->pendingRecoveryAction = DatabaseRelocationRecoveryAction::FinishSourceCleanup;
  current->footprintBytes = databaseFootprintBytes(current->databasePath);
  const auto valid = validatePending(*current->pendingRelocation, current->databasePath);
  if (!valid)
  {
    return std::unexpected(valid.error());
  }
  const auto written = writeManifest(*current);
  if (!written)
  {
    return std::unexpected(written.error());
  }
  return current;
}

std::expected<DatabaseStorageLocation, QString>
  DatabaseStorageManifest::reactivateSourceAfterActivationFailure(
    const DatabaseStorageLocation& location, const QString& operationId)
{
  auto current = refresh(location);
  if (!current)
  {
    return current;
  }
  if (
    !current->pendingRelocation.has_value()
    || current->pendingRelocation->operationId != operationId
    || current->pendingRelocation->phase != DatabaseRelocationPhase::DestinationActivated)
  {
    return std::unexpected(
      QStringLiteral("The source database cannot be reactivated for this pending relocation."));
  }
  auto parents = validateRelocationParents(*current->pendingRelocation);
  if (!parents)
  {
    return std::unexpected(parents.error());
  }
  auto destination = validatePublishedDestination(*current->pendingRelocation);
  if (!destination)
  {
    return std::unexpected(destination.error());
  }
  auto source = validateRecordedSource(*current->pendingRelocation);
  if (!source)
  {
    return std::unexpected(source.error());
  }
  current->pendingRelocation->phase =
    DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure;
  current->databasePath = current->pendingRelocation->sourceDatabasePath;
  current->pendingRecoveryAction =
    DatabaseRelocationRecoveryAction::ResolveDestinationActivationFailure;
  current->footprintBytes = databaseFootprintBytes(current->databasePath);
  const auto valid = validatePending(*current->pendingRelocation, current->databasePath);
  if (!valid)
  {
    return std::unexpected(valid.error());
  }
  const auto written = writeManifest(*current);
  if (!written)
  {
    return std::unexpected(written.error());
  }
  return current;
}

std::expected<void, QString> DatabaseStorageManifest::validateSourceCleanup(
  const DatabaseStorageLocation& location, const QString& operationId, bool* sourceAlreadyRemoved)
{
  if (sourceAlreadyRemoved != nullptr) *sourceAlreadyRemoved = false;
  auto current = refresh(location);
  if (!current)
  {
    return std::unexpected(current.error());
  }
  if (
    !current->pendingRelocation.has_value()
    || current->pendingRelocation->operationId != operationId
    || current->pendingRelocation->phase != DatabaseRelocationPhase::DestinationActivated)
  {
    return std::unexpected(
      QStringLiteral("The source cleanup does not match an activated relocation."));
  }
  const PendingDatabaseRelocation& pending = *current->pendingRelocation;
  if (!pending.sourceDatabaseIdentity.has_value())
  {
    return std::unexpected(QStringLiteral(
      "The inactive source has no durable physical identity; it was retained."));
  }
  auto parents = validateRelocationParents(pending);
  if (!parents)
  {
    return std::unexpected(parents.error());
  }
  auto source = validateRecordedSource(pending);
  if (!source)
  {
    // An interrupted cleanup may have deleted the old source, or put the compatibility guard in its
    // place, before the record was cleared. Accept only a name confirmed missing under the recorded
    // parent, or that exact guard. On access errors or any other object, keep the recovery state.
    if (!pending.sourceParentIdentity || pending.intent == DatabaseRelocationIntent::UseExisting)
      return std::unexpected(source.error());
    auto parent = inspectPhysicalDirectoryForNamespaceLease(
      nativePath(QFileInfo(pending.sourceDatabasePath).absolutePath()));
    if (!parent) return std::unexpected(source.error());
    const DatabaseStoragePhysicalIdentity parentIdentity{
      parent->identity.volumeSerial, fileIdBytes(parent->identity.fileId),
      parent->identity.attributes, parent->identity.reparseTag, true};
    if (!parentIdentity.sameObject(*pending.sourceParentIdentity))
      return std::unexpected(source.error());
    auto child = inspectPhysicalChildForMetadata(
      *parent, nativePath(QFileInfo(pending.sourceDatabasePath).fileName()));
    if (child)
    {
      const auto guard = capturePhysicalIdentity(pending.sourceDatabasePath, false);
      if ((!samePath(pending.sourceDatabasePath, current->defaultDatabasePath)
           && !samePath(pending.sourceDatabasePath, current->roamingDatabasePath))
          || !guard
          || !DatabaseRelocationService::validateCompatibilityGuard(pending.sourceDatabasePath, *guard))
        return std::unexpected(source.error());
    }
    else if (!isAuthoritativeMissingComponent(child.error()))
      return std::unexpected(source.error());
    auto destination = validatePublishedDestination(pending);
    if (destination && sourceAlreadyRemoved != nullptr) *sourceAlreadyRemoved = true;
    return destination;
  }
  return validatePublishedDestination(pending);
}

std::expected<void, QString> DatabaseStorageManifest::validateTemporaryCleanup(
  const DatabaseStorageLocation& location, const QString& operationId)
{
  auto current = refresh(location);
  if (!current)
  {
    return std::unexpected(current.error());
  }
  if (
    !current->pendingRelocation.has_value()
    || current->pendingRelocation->operationId != operationId
    || (current->pendingRelocation->phase != DatabaseRelocationPhase::Copying
        && current->pendingRelocation->phase != DatabaseRelocationPhase::CopyReady
        && current->pendingRelocation->phase
             != DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure))
  {
    return std::unexpected(
      QStringLiteral("Temporary cleanup does not match an unpublished relocation."));
  }
  const PendingDatabaseRelocation& pending = *current->pendingRelocation;
  auto parent = validateRecordedIdentity(
    QFileInfo(pending.destinationDatabasePath).absolutePath(),
    true,
    pending.destinationParentIdentity,
    QStringLiteral("destination parent"));
  if (!parent)
  {
    return std::unexpected(parent.error());
  }
  if (pending.destinationGuardIdentity
      && pending.phase == DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure)
  {
    if (QFileInfo::exists(pending.temporaryDatabasePath + QStringLiteral(".guard")))
      return std::unexpected(QStringLiteral("The compatibility guard must be restored before temporary cleanup."));
    auto restoredGuard = validateRecordedIdentity(
      pending.destinationDatabasePath, false, pending.destinationGuardIdentity,
      QStringLiteral("restored compatibility guard"));
    if (!restoredGuard) return restoredGuard;
  }
  if (
    (pending.phase == DatabaseRelocationPhase::CopyReady
     || pending.phase == DatabaseRelocationPhase::SourceReactivatedAfterActivationFailure)
    && QFileInfo::exists(pending.temporaryDatabasePath))
  {
    return validateRecordedIdentity(
      pending.temporaryDatabasePath,
      false,
      pending.preparedDatabaseIdentity,
      QStringLiteral("prepared database"));
  }
  return {};
}

std::expected<DatabaseStorageLocation, QString> DatabaseStorageManifest::clearPendingRelocation(
  const DatabaseStorageLocation& location, const QString& operationId)
{
  auto current = refresh(location);
  if (!current)
  {
    return current;
  }
  if (
    !current->pendingRelocation.has_value()
    || current->pendingRelocation->operationId != operationId
    || current->pendingRelocation->phase == DatabaseRelocationPhase::DestinationPublished)
  {
    return std::unexpected(
      QStringLiteral("The pending database relocation cannot be cleared in its current phase."));
  }
  if (current->pendingRelocation->destinationGuardIdentity
      && QFileInfo::exists(current->pendingRelocation->temporaryDatabasePath + QStringLiteral(".guard")))
    return std::unexpected(QStringLiteral("The compatibility guard recovery record cannot be cleared before its backup is settled."));
  current->pendingRelocation.reset();
  current->pendingRecoveryAction = DatabaseRelocationRecoveryAction::None;
  // Activating an existing database records the source as the old copy. After a rollback that source
  // is the active database again.
  if (samePath(current->inactiveBackupDatabasePath, current->databasePath))
    current->inactiveBackupDatabasePath.clear();
  const auto written = writeManifest(*current);
  if (!written)
  {
    return std::unexpected(written.error());
  }
  return current;
}

std::expected<DatabaseStoragePhysicalIdentity, QString>
  DatabaseStorageManifest::capturePhysicalIdentity(const QString& path, const bool directory)
{
  const QString absolute = absolutePath(path);
  if (absolute.isEmpty())
  {
    return std::unexpected(QStringLiteral("The identity path is not absolute."));
  }
  FileInspectionResult inspected =
    directory ? inspectPhysicalDirectoryForNamespaceLease(nativePath(absolute))
              : inspectPhysicalFile(nativePath(absolute));
  if (!inspected)
  {
    return std::unexpected(identityErrorText(inspected.error()));
  }
  const PhysicalFileIdentity& physical = inspected->identity;
  const bool isDirectory = (physical.attributes & kDirectoryAttribute) != 0U;
  if (isDirectory != directory)
  {
    return std::unexpected(
      directory ? QStringLiteral("The identity path is not a directory.")
                : QStringLiteral("The identity path is not a regular file."));
  }
  DatabaseStoragePhysicalIdentity identity;
  identity.volumeSerial = physical.volumeSerial;
  identity.fileId = fileIdBytes(physical.fileId);
  identity.attributes = physical.attributes;
  identity.reparseTag = physical.reparseTag;
  identity.directory = directory;
  if (!identity.valid())
  {
    return std::unexpected(
      QStringLiteral("The identity path is a reparse point or has incomplete metadata."));
  }
  return identity;
}

std::expected<void, QString> DatabaseStorageManifest::validatePhysicalIdentity(
  const QString& path,
  const bool directory,
  const DatabaseStoragePhysicalIdentity& expected)
{
  if (!expected.valid() || expected.directory != directory)
  {
    return std::unexpected(QStringLiteral("The recorded physical identity is invalid."));
  }
  auto current = capturePhysicalIdentity(path, directory);
  if (!current)
  {
    return std::unexpected(current.error());
  }
  if (!current->sameObject(expected))
  {
    return std::unexpected(
      QStringLiteral("The locator now resolves to a different physical object."));
  }
  return {};
}

qint64 DatabaseStorageManifest::databaseFootprintBytes(const QString& databasePath)
{
  const QString absoluteDatabasePath = absolutePath(databasePath);
  if (absoluteDatabasePath.isEmpty())
  {
    return 0;
  }
  qint64 bytes = 0;
  for (const QString& suffix :
       {QString(), QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")})
  {
    const QFileInfo info(absoluteDatabasePath + suffix);
    if (info.isFile() && info.size() > 0)
    {
      bytes += info.size();
    }
  }
  return bytes;
}

}  // namespace dedup
