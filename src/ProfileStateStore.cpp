#include "ProfileStateStore.h"

#include "AppDataPaths.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"

#include <QtCore/QDateTime>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonParseError>
#include <QtCore/QSaveFile>
#include <QtCore/QSet>
#include <QtCore/QStandardPaths>
#include <QtCore/QUuid>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <QtSql/QSqlRecord>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace dedup {
namespace {

constexpr qsizetype kMaximumExportBytes = 16 * 1024 * 1024;
constexpr int kMaximumScopeRows = 100'000;
constexpr int kMaximumLocatorRows = 100'000;
constexpr qsizetype kMaximumProvenanceBytes = 1024 * 1024;
constexpr QLatin1StringView kDatabaseFileName("dedup_profile_state.sqlite");
constexpr QLatin1StringView kExportFormat("fs-dedup-profile-state");
constexpr qsizetype kPhysicalIdentityBytes = 24;

QString sqlError(const QSqlQuery& query, const QString& context)
{
  const QString detail = query.lastError().text();
  return detail.isEmpty() ? context : QStringLiteral("%1: %2").arg(context, detail);
}

QString sqlError(const QSqlDatabase& database, const QString& context)
{
  const QString detail = database.lastError().text();
  return detail.isEmpty() ? context : QStringLiteral("%1: %2").arg(context, detail);
}

void setError(QString* errorMessage, QString message)
{
  if (errorMessage != nullptr)
  {
    *errorMessage = std::move(message);
  }
}

bool samePath(const QString& lhs, const QString& rhs)
{
#ifdef Q_OS_WIN
  constexpr Qt::CaseSensitivity sensitivity = Qt::CaseInsensitive;
#else
  constexpr Qt::CaseSensitivity sensitivity = Qt::CaseSensitive;
#endif
  return QDir::cleanPath(QFileInfo(lhs).absoluteFilePath())
           .compare(QDir::cleanPath(QFileInfo(rhs).absoluteFilePath()), sensitivity)
    == 0;
}

bool isAbsoluteFilePath(const QString& path)
{
  return !path.isEmpty() && QDir::isAbsolutePath(path) && !QFileInfo(path).isDir();
}

bool validText(const QString& value)
{
  return !value.trimmed().isEmpty() && !value.contains(QChar::Null);
}

std::expected<QString, QString> canonicalWindowsPath(
  const QString& value,
  const QString& fieldName)
{
  if (!validText(value))
  {
    return std::unexpected(QStringLiteral("The profile %1 path is empty.").arg(fieldName));
  }
  const auto parsed = parseWindowsAbsoluteLocator(value);
  if (!parsed)
  {
    return std::unexpected(
      QStringLiteral("The profile %1 path is not a valid Windows absolute locator (%2).")
        .arg(fieldName, pathSyntaxErrorName(parsed.error())));
  }
  return parsed->lexical();
}

QString canonicalIdentityKey(const QString& canonicalPath)
{
#ifdef Q_OS_WIN
  // NTFS can make a single directory case-sensitive, so two scopes whose paths differ only in case
  // may be different folders. Use the no-follow physical identity when the folder exists. An
  // unavailable path keeps its text key, so opening a profile while a scope is offline doesn't turn
  // it into a new configuration.
  const QString nativePath = QDir::toNativeSeparators(canonicalPath);
  const DWORD attributes = GetFileAttributesW(
    reinterpret_cast<LPCWSTR>(nativePath.utf16()));
  if (attributes != INVALID_FILE_ATTRIBUTES)
  {
    const DWORD flags =
      (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0U
        ? FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT
        : FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT;
    const HANDLE handle = CreateFileW(
      reinterpret_cast<LPCWSTR>(nativePath.utf16()),
      FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr,
      OPEN_EXISTING,
      flags,
      nullptr);
    if (handle != INVALID_HANDLE_VALUE)
    {
      FILE_ID_INFO identity{};
      const BOOL queried = GetFileInformationByHandleEx(
        handle, FileIdInfo, &identity, static_cast<DWORD>(sizeof(identity)));
      CloseHandle(handle);
      if (queried != FALSE)
      {
        const QByteArray fileId(
          reinterpret_cast<const char*>(identity.FileId.Identifier),
          static_cast<qsizetype>(sizeof(identity.FileId.Identifier)));
        return QStringLiteral("physical:%1:%2")
          .arg(QString::number(identity.VolumeSerialNumber, 16),
               QString::fromLatin1(fileId.toHex()));
      }
    }
  }
#endif
  return normalizePathForCompare(canonicalPath);
}

bool sameRecordProvenance(
  const ProfileLocatorExclusionRecord& lhs,
  const ProfileLocatorExclusionRecord& rhs)
{
  return canonicalIdentityKey(lhs.anchorScope) == canonicalIdentityKey(rhs.anchorScope)
      && lhs.sourceCacheIdentity == rhs.sourceCacheIdentity
      && lhs.sourceIssueId == rhs.sourceIssueId
      && lhs.sourceIssueOperation == rhs.sourceIssueOperation
      && lhs.sourceIssueTimestampMs == rhs.sourceIssueTimestampMs
      && lhs.createdMs == rhs.createdMs;
}

bool validScopeKind(const int value)
{
  return value == static_cast<int>(ProfileScopeKind::Included)
      || value == static_cast<int>(ProfileScopeKind::Excluded);
}

std::expected<QByteArray, QString> capturePhysicalIdentity(
  const QString& path,
  const bool directory)
{
  const QFileInfo info(path);
  if ((directory && !info.isDir()) || (!directory && !info.isFile()))
  {
    return std::unexpected(
      QStringLiteral("The profile %1 does not exist as the expected object.")
        .arg(directory ? QStringLiteral("directory") : QStringLiteral("database file")));
  }

#ifdef Q_OS_WIN
  const QString nativePath = QDir::toNativeSeparators(info.absoluteFilePath());
  // The database path is fixed and belongs to the application. Open it with normal sharing so
  // SQLite can work, then bind to the physical file and don't trust the path on later accesses.
  const DWORD attributes = directory ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL;
  HANDLE handle = CreateFileW(
    reinterpret_cast<LPCWSTR>(nativePath.utf16()),
    0,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    attributes,
    nullptr);
  if (handle == INVALID_HANDLE_VALUE)
  {
    return std::unexpected(
      QStringLiteral("The profile %1 identity could not be opened (native error %2).")
        .arg(directory ? QStringLiteral("directory") : QStringLiteral("database file"))
        .arg(static_cast<quint32>(GetLastError())));
  }

  QByteArray result(kPhysicalIdentityBytes, '\0');
  FILE_ID_INFO fileIdInfo{};
  bool captured = GetFileInformationByHandleEx(
    handle, FileIdInfo, &fileIdInfo, static_cast<DWORD>(sizeof(fileIdInfo))) != FALSE;
  if (captured)
  {
    std::memcpy(result.data(), &fileIdInfo.VolumeSerialNumber, sizeof(fileIdInfo.VolumeSerialNumber));
    std::memcpy(result.data() + sizeof(fileIdInfo.VolumeSerialNumber), fileIdInfo.FileId.Identifier, 16);
  }
  else
  {
    BY_HANDLE_FILE_INFORMATION legacyInfo{};
    captured = GetFileInformationByHandle(handle, &legacyInfo) != FALSE;
    if (captured)
    {
      const quint64 volumeSerial = legacyInfo.dwVolumeSerialNumber;
      std::memcpy(result.data(), &volumeSerial, sizeof(volumeSerial));
      std::memcpy(result.data() + sizeof(volumeSerial), &legacyInfo.nFileIndexHigh, sizeof(legacyInfo.nFileIndexHigh));
      std::memcpy(
        result.data() + sizeof(volumeSerial) + sizeof(legacyInfo.nFileIndexHigh),
        &legacyInfo.nFileIndexLow,
        sizeof(legacyInfo.nFileIndexLow));
    }
  }
  CloseHandle(handle);
  if (!captured)
  {
    return std::unexpected(
      QStringLiteral("The profile %1 physical identity could not be queried (native error %2).")
        .arg(directory ? QStringLiteral("directory") : QStringLiteral("database file"))
        .arg(static_cast<quint32>(GetLastError())));
  }
  return result;
#else
  // Lets the store build on non-Windows hosts for static tests. Inode, size and change time are the
  // best identity Qt alone offers. Windows uses the volume serial and full file ID above.
  QByteArray result(kPhysicalIdentityBytes, '\0');
  const quint64 inode = static_cast<quint64>(info.fileInode());
  const quint64 size = static_cast<quint64>(qMax<qint64>(0, info.size()));
  const quint64 changed = static_cast<quint64>(qMax<qint64>(0, info.metadataChangeTime().toMSecsSinceEpoch()));
  std::memcpy(result.data(), &inode, sizeof(inode));
  std::memcpy(result.data() + sizeof(inode), &size, sizeof(size));
  std::memcpy(result.data() + sizeof(inode) + sizeof(size), &changed, sizeof(changed));
  return result;
#endif
}

std::expected<QByteArray, QString> captureProfileObjectIdentity(
  const QString& databasePath,
  const bool directory)
{
  return capturePhysicalIdentity(databasePath, directory);
}

bool execSql(QSqlDatabase& database, const QString& statement, QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.exec(statement))
  {
    setError(errorMessage, sqlError(query, QStringLiteral("Failed to execute profile-state SQL")));
    return false;
  }
  return true;
}

bool tableExists(QSqlDatabase& database, const QString& tableName, QString* errorMessage)
{
  QSqlQuery query(database);
  query.setForwardOnly(true);
  if (!query.prepare(QStringLiteral(
        "SELECT 1 FROM sqlite_schema WHERE type='table' AND name=? LIMIT 1")))
  {
    setError(errorMessage, sqlError(query, QStringLiteral("Failed to inspect profile-state schema")));
    return false;
  }
  query.bindValue(0, tableName);
  if (!query.exec())
  {
    setError(errorMessage, sqlError(query, QStringLiteral("Failed to inspect profile-state table")));
    return false;
  }
  const bool found = query.next();
  if (!found && query.lastError().isValid())
  {
    setError(errorMessage, sqlError(query, QStringLiteral("Failed while inspecting profile-state table")));
  }
  return found;
}

bool tableRowCountWithinLimit(
  QSqlDatabase& database,
  const QString& tableName,
  const qsizetype maximumRows,
  QString* errorMessage)
{
  QSqlQuery query(database);
  if (!query.exec(QStringLiteral(
        "SELECT COUNT(*) FROM (SELECT 1 FROM %1 LIMIT %2)")
                    .arg(tableName)
                    .arg(maximumRows + 1))
      || !query.next())
  {
    setError(
      errorMessage,
      sqlError(query, QStringLiteral("Failed to count bounded profile rows in '%1'").arg(tableName)));
    return false;
  }
  const qint64 rows = query.value(0).toLongLong();
  if (rows > maximumRows)
  {
    setError(
      errorMessage,
      QStringLiteral("The profile table '%1' exceeds its %2-row safety limit.")
        .arg(tableName)
        .arg(maximumRows));
    return false;
  }
  return true;
}

void appendUint64(QByteArray* bytes, const quint64 value)
{
  for (int index = 0; index < 8; ++index)
  {
    bytes->append(static_cast<char>((value >> (index * 8)) & 0xffU));
  }
}

void appendBytes(QByteArray* output, const QByteArray& bytes)
{
  appendUint64(output, static_cast<quint64>(bytes.size()));
  output->append(bytes);
}

void appendText(QByteArray* output, const QString& value)
{
  appendBytes(output, value.toUtf8());
}

QByteArray digestForSnapshot(const ProfileConfigurationSnapshot& snapshot)
{
  struct ScopeKey
  {
    QByteArray path;
    bool enabled = true;
  };
  QVector<ScopeKey> included;
  QVector<ScopeKey> excluded;
  included.reserve(snapshot.includedScopes.size());
  excluded.reserve(snapshot.excludedScopes.size());
  for (const ProfileScopeRecord& scope : snapshot.includedScopes)
  {
    included.push_back({scope.path.toUtf8(), scope.enabled});
  }
  for (const ProfileScopeRecord& scope : snapshot.excludedScopes)
  {
    excluded.push_back({scope.path.toUtf8(), scope.enabled});
  }
  const auto scopeLess = [](const ScopeKey& lhs, const ScopeKey& rhs) {
    if (lhs.path != rhs.path)
    {
      return lhs.path < rhs.path;
    }
    return lhs.enabled < rhs.enabled;
  };
  std::sort(included.begin(), included.end(), scopeLess);
  std::sort(excluded.begin(), excluded.end(), scopeLess);

  QVector<ProfileLocatorExclusionRecord> locators = snapshot.locatorExclusions;
  std::sort(locators.begin(), locators.end(), [](const auto& lhs, const auto& rhs) {
    const QByteArray left = lhs.path.toUtf8();
    const QByteArray right = rhs.path.toUtf8();
    if (left != right)
    {
      return left < right;
    }
    if (lhs.anchorScope != rhs.anchorScope)
    {
      return lhs.anchorScope < rhs.anchorScope;
    }
    if (lhs.sourceCacheIdentity != rhs.sourceCacheIdentity)
    {
      return lhs.sourceCacheIdentity < rhs.sourceCacheIdentity;
    }
    if (lhs.sourceIssueId != rhs.sourceIssueId)
    {
      return lhs.sourceIssueId < rhs.sourceIssueId;
    }
    if (lhs.sourceIssueOperation != rhs.sourceIssueOperation)
    {
      return lhs.sourceIssueOperation < rhs.sourceIssueOperation;
    }
    if (lhs.sourceIssueTimestampMs != rhs.sourceIssueTimestampMs)
    {
      return lhs.sourceIssueTimestampMs < rhs.sourceIssueTimestampMs;
    }
    return lhs.createdMs < rhs.createdMs;
  });

  QByteArray canonical;
  canonical.reserve(128);
  canonical.append("fs-dedup-profile-state-v1", 25);
  appendUint64(&canonical, static_cast<quint64>(included.size()));
  for (const ScopeKey& scope : included)
  {
    canonical.append('\0');
    appendBytes(&canonical, scope.path);
    canonical.append(scope.enabled ? '\1' : '\0');
  }
  appendUint64(&canonical, static_cast<quint64>(excluded.size()));
  for (const ScopeKey& scope : excluded)
  {
    canonical.append('\1');
    appendBytes(&canonical, scope.path);
    canonical.append(scope.enabled ? '\1' : '\0');
  }
  appendUint64(&canonical, static_cast<quint64>(locators.size()));
  for (const ProfileLocatorExclusionRecord& exclusion : locators)
  {
    canonical.append('\2');
    appendText(&canonical, exclusion.path);
    appendText(&canonical, exclusion.anchorScope);
    appendBytes(&canonical, exclusion.sourceCacheIdentity);
    appendUint64(&canonical, static_cast<quint64>(exclusion.sourceIssueId));
    appendText(&canonical, exclusion.sourceIssueOperation);
    appendUint64(&canonical, static_cast<quint64>(exclusion.sourceIssueTimestampMs));
    appendUint64(&canonical, static_cast<quint64>(exclusion.createdMs));
  }
  return QCryptographicHash::hash(canonical, QCryptographicHash::Sha256);
}

bool canonicalizeSnapshotValues(
  ProfileConfigurationSnapshot* snapshot,
  QString* errorMessage)
{
  if (snapshot == nullptr)
  {
    setError(errorMessage, QStringLiteral("The profile configuration is missing."));
    return false;
  }
  if (snapshot->includedScopes.size() > kMaximumScopeRows
      || snapshot->excludedScopes.size() > kMaximumScopeRows
      || snapshot->locatorExclusions.size() > kMaximumLocatorRows)
  {
    setError(errorMessage, QStringLiteral("The profile configuration contains too many rows."));
    return false;
  }

  auto canonicalizeScopes = [&](QVector<ProfileScopeRecord>* scopes, const ProfileScopeKind kind) {
    QVector<ProfileScopeRecord> canonical;
    canonical.reserve(scopes->size());
    QHash<QString, bool> seen;
    seen.reserve(scopes->size());
    const QString kindName = kind == ProfileScopeKind::Included
                               ? QStringLiteral("included scope")
                               : QStringLiteral("excluded scope");
    for (const ProfileScopeRecord& input : *scopes)
    {
      const auto path = canonicalWindowsPath(input.path, kindName);
      if (!path)
      {
        setError(errorMessage, path.error());
        return false;
      }
      const QString key = canonicalIdentityKey(*path);
      if (key.isEmpty())
      {
        setError(errorMessage, QStringLiteral("The profile %1 path has no canonical identity.").arg(kindName));
        return false;
      }
      const auto existing = seen.constFind(key);
      if (existing != seen.cend())
      {
        if (existing.value() != input.enabled)
        {
          setError(
            errorMessage,
            QStringLiteral("The profile contains conflicting %1 entries for the same path.").arg(kindName));
          return false;
        }
        continue;
      }
      seen.insert(key, input.enabled);
      canonical.push_back(ProfileScopeRecord{*path, input.enabled});
    }
    *scopes = std::move(canonical);
    return true;
  };

  if (!canonicalizeScopes(&snapshot->includedScopes, ProfileScopeKind::Included)
      || !canonicalizeScopes(&snapshot->excludedScopes, ProfileScopeKind::Excluded))
  {
    return false;
  }

  QVector<ProfileLocatorExclusionRecord> canonicalLocators;
  canonicalLocators.reserve(snapshot->locatorExclusions.size());
  QHash<QString, qsizetype> locatorIndexes;
  locatorIndexes.reserve(snapshot->locatorExclusions.size());
  for (const ProfileLocatorExclusionRecord& input : snapshot->locatorExclusions)
  {
    const auto path = canonicalWindowsPath(input.path, QStringLiteral("locator exclusion"));
    if (!path)
    {
      setError(errorMessage, path.error());
      return false;
    }
    const auto anchor = canonicalWindowsPath(input.anchorScope, QStringLiteral("locator anchor scope"));
    if (!anchor)
    {
      setError(errorMessage, anchor.error());
      return false;
    }
    const QString key = canonicalIdentityKey(*path);
    if (key.isEmpty())
    {
      setError(errorMessage, QStringLiteral("The locator exclusion has no canonical identity."));
      return false;
    }
    ProfileLocatorExclusionRecord normalized = input;
    normalized.path = *path;
    normalized.anchorScope = *anchor;
    const auto existing = locatorIndexes.constFind(key);
    if (existing != locatorIndexes.cend())
    {
      if (!sameRecordProvenance(canonicalLocators.at(existing.value()), normalized))
      {
        setError(
          errorMessage,
          QStringLiteral("The profile contains conflicting locator exclusions for the same path."));
        return false;
      }
      continue;
    }
    locatorIndexes.insert(key, canonicalLocators.size());
    canonicalLocators.push_back(std::move(normalized));
  }
  snapshot->locatorExclusions = std::move(canonicalLocators);
  return true;
}

void absorbIntrinsicProtectedConfiguration(ProfileConfigurationSnapshot* snapshot)
{
#ifdef Q_OS_WIN
  if (snapshot == nullptr)
  {
    return;
  }
  const auto isProtected = [](const QString& path) {
    // The user controls profile rows. Resolve aliases here so a junction, DOS 8.3 or volume-GUID
    // spelling of the executable's directory is caught before scan authorization. The traversal
    // policy on the hot path only does the cheap no-follow check.
    return dedup::isIntrinsicProtectedRootFilesystemPath(
      dedup::nativePath(path), true);
  };
  auto removeProtectedScopes = [&isProtected](QVector<ProfileScopeRecord>* scopes) {
    const auto oldEnd = scopes->end();
    scopes->erase(
      std::remove_if(scopes->begin(), oldEnd, [&isProtected](const ProfileScopeRecord& scope) {
        return isProtected(scope.path);
      }),
      oldEnd);
  };
  removeProtectedScopes(&snapshot->includedScopes);
  removeProtectedScopes(&snapshot->excludedScopes);
  snapshot->locatorExclusions.erase(
    std::remove_if(
      snapshot->locatorExclusions.begin(),
      snapshot->locatorExclusions.end(),
      [&isProtected](const ProfileLocatorExclusionRecord& exclusion) {
        return isProtected(exclusion.path) || isProtected(exclusion.anchorScope);
      }),
    snapshot->locatorExclusions.end());
#else
  static_cast<void>(snapshot);
#endif
}

bool sameConfigurationIdentity(
  const ProfileConfigurationSnapshot& lhs,
  const ProfileConfigurationSnapshot& rhs)
{
  const auto sameScopes = [](const QVector<ProfileScopeRecord>& left,
                             const QVector<ProfileScopeRecord>& right) {
    if (left.size() != right.size())
    {
      return false;
    }
    QHash<QString, bool> rightByIdentity;
    rightByIdentity.reserve(right.size());
    for (const ProfileScopeRecord& scope : right)
    {
      rightByIdentity.insert(canonicalIdentityKey(scope.path), scope.enabled);
    }
    for (const ProfileScopeRecord& scope : left)
    {
      const QString key = canonicalIdentityKey(scope.path);
      const auto match = rightByIdentity.constFind(key);
      if (key.isEmpty() || match == rightByIdentity.cend() || match.value() != scope.enabled)
      {
        return false;
      }
    }
    return true;
  };

  if (!sameScopes(lhs.includedScopes, rhs.includedScopes)
      || !sameScopes(lhs.excludedScopes, rhs.excludedScopes)
      || lhs.locatorExclusions.size() != rhs.locatorExclusions.size())
  {
    return false;
  }

  QHash<QString, const ProfileLocatorExclusionRecord*> rightLocators;
  rightLocators.reserve(rhs.locatorExclusions.size());
  for (const ProfileLocatorExclusionRecord& exclusion : rhs.locatorExclusions)
  {
    rightLocators.insert(canonicalIdentityKey(exclusion.path), &exclusion);
  }
  for (const ProfileLocatorExclusionRecord& exclusion : lhs.locatorExclusions)
  {
    const QString key = canonicalIdentityKey(exclusion.path);
    const auto match = rightLocators.constFind(key);
    if (key.isEmpty() || match == rightLocators.cend()
        || !sameRecordProvenance(exclusion, *match.value()))
    {
      return false;
    }
  }
  return true;
}

bool validateSnapshotValues(
  const ProfileConfigurationSnapshot& snapshot,
  QString* errorMessage)
{
  if (snapshot.includedScopes.size() > kMaximumScopeRows
      || snapshot.excludedScopes.size() > kMaximumScopeRows
      || snapshot.locatorExclusions.size() > kMaximumLocatorRows)
  {
    setError(errorMessage, QStringLiteral("The profile configuration contains too many rows."));
    return false;
  }
  QSet<QString> included;
  QSet<QString> excluded;
  for (const ProfileScopeRecord& scope : snapshot.includedScopes)
  {
    const QString key = canonicalIdentityKey(scope.path);
    if (!validText(scope.path) || key.isEmpty() || included.contains(key))
    {
      setError(errorMessage, QStringLiteral("The included-scope configuration contains a duplicate or invalid path."));
      return false;
    }
    included.insert(key);
  }
  for (const ProfileScopeRecord& scope : snapshot.excludedScopes)
  {
    const QString key = canonicalIdentityKey(scope.path);
    if (!validText(scope.path) || key.isEmpty() || excluded.contains(key))
    {
      setError(errorMessage, QStringLiteral("The excluded-scope configuration contains a duplicate or invalid path."));
      return false;
    }
    excluded.insert(key);
  }
  QSet<QString> locatorPaths;
  for (const ProfileLocatorExclusionRecord& exclusion : snapshot.locatorExclusions)
  {
    const QString pathKey = canonicalIdentityKey(exclusion.path);
    const QString anchorKey = canonicalIdentityKey(exclusion.anchorScope);
    if (!validText(exclusion.path) || !validText(exclusion.anchorScope)
        || pathKey.isEmpty() || anchorKey.isEmpty() || locatorPaths.contains(pathKey)
        || exclusion.sourceIssueId < 0 || exclusion.sourceIssueTimestampMs < 0
        || exclusion.createdMs < 0 || exclusion.sourceCacheIdentity.size() > kMaximumProvenanceBytes
        || exclusion.sourceIssueOperation.contains(QChar::Null))
    {
      setError(errorMessage, QStringLiteral("The locator-exclusion configuration contains a duplicate or invalid record."));
      return false;
    }
    locatorPaths.insert(pathKey);
  }
  return true;
}

bool loadMetadataFromDatabase(
  QSqlDatabase& database,
  qint64* revision,
  QByteArray* digest,
  qint64* updatedMs,
  ProfileStateProvenance* provenance,
  QString* errorMessage)
{
  QSqlQuery query(database);
  query.setForwardOnly(true);
  if (!query.exec(QStringLiteral(
        "SELECT schema_version, revision, config_digest, updated_ms, initialization_state, "
        "initialization_origin, source_cache_identity, source_schema_version, "
        "initialized_ms FROM profile_metadata "
        "WHERE singleton=1")))
  {
    setError(errorMessage, sqlError(query, QStringLiteral("Failed to load profile-state metadata")));
    return false;
  }
  if (!query.next())
  {
    setError(errorMessage, QStringLiteral("The profile-state metadata is missing or invalid."));
    return false;
  }

  const int schemaVersion = query.value(0).toInt();
  const qint64 loadedRevision = query.value(1).toLongLong();
  const QByteArray loadedDigest = query.value(2).toByteArray();
  const qint64 loadedUpdatedMs = query.value(3).toLongLong();
  const int initializationState = query.value(4).toInt();
  const QString initializationOrigin = query.value(5).toString();
  const QByteArray sourceCacheIdentity = query.value(6).toByteArray();
  const int sourceSchemaVersion = query.value(7).toInt();
  const qint64 initializedMs = query.value(8).toLongLong();
  const bool valid =
    schemaVersion == kProfileStateSchemaVersion
    && loadedRevision >= 0
    && loadedDigest.size() == 32
    && loadedUpdatedMs >= 0
    && initializationState >= static_cast<int>(ProfileInitializationState::Uninitialized)
    && initializationState <= static_cast<int>(ProfileInitializationState::Initialized)
    && validText(initializationOrigin)
    && sourceCacheIdentity.size() <= kMaximumProvenanceBytes
    && sourceSchemaVersion >= 0
    && initializedMs >= 0
    && !query.next();
  if (!valid)
  {
    setError(errorMessage, QStringLiteral("The profile-state metadata is missing or invalid."));
    return false;
  }
  *revision = loadedRevision;
  *digest = loadedDigest;
  *updatedMs = loadedUpdatedMs;
  if (provenance != nullptr)
  {
    provenance->state = static_cast<ProfileInitializationState>(initializationState);
    provenance->origin = initializationOrigin;
    provenance->sourceCacheIdentity = sourceCacheIdentity;
    provenance->sourceSchemaVersion = sourceSchemaVersion;
    provenance->initializedMs = initializedMs;
  }
  return true;
}

bool loadRowsFromDatabase(
  QSqlDatabase& database,
  ProfileConfigurationSnapshot* snapshot,
  QString* errorMessage)
{
  // Count through a LIMIT subquery so a malformed database can't make the loader read an unlimited
  // number of policy rows before the in-memory limits apply.
  if (!tableRowCountWithinLimit(
        database, QStringLiteral("profile_scopes"), kMaximumScopeRows, errorMessage)
      || !tableRowCountWithinLimit(
        database, QStringLiteral("profile_locator_exclusions"), kMaximumLocatorRows, errorMessage))
  {
    return false;
  }
  snapshot->includedScopes.clear();
  snapshot->excludedScopes.clear();
  snapshot->locatorExclusions.clear();
  QSqlQuery scopes(database);
  scopes.setForwardOnly(true);
  if (!scopes.exec(QStringLiteral(
        "SELECT scope_kind, path, enabled FROM profile_scopes "
        "ORDER BY scope_kind, path")))
  {
    setError(errorMessage, sqlError(scopes, QStringLiteral("Failed to load profile scopes")));
    return false;
  }
  while (scopes.next())
  {
    const int kind = scopes.value(0).toInt();
    ProfileScopeRecord record{scopes.value(1).toString(), scopes.value(2).toInt() != 0};
    if (!validScopeKind(kind))
    {
      setError(errorMessage, QStringLiteral("The profile scope table contains an invalid scope kind."));
      return false;
    }
    if (kind == static_cast<int>(ProfileScopeKind::Included))
    {
      snapshot->includedScopes.push_back(std::move(record));
    }
    else
    {
      snapshot->excludedScopes.push_back(std::move(record));
    }
  }

  QSqlQuery locators(database);
  locators.setForwardOnly(true);
  if (!locators.exec(QStringLiteral(
        "SELECT path, anchor_scope, source_cache_identity, source_issue_id, "
        "source_issue_operation, source_issue_timestamp_ms, created_ms "
        "FROM profile_locator_exclusions ORDER BY path")))
  {
    setError(errorMessage, sqlError(locators, QStringLiteral("Failed to load locator exclusions")));
    return false;
  }
  while (locators.next())
  {
    ProfileLocatorExclusionRecord record;
    record.path = locators.value(0).toString();
    record.anchorScope = locators.value(1).toString();
    record.sourceCacheIdentity = locators.value(2).toByteArray();
    record.sourceIssueId = locators.value(3).toLongLong();
    record.sourceIssueOperation = locators.value(4).toString();
    record.sourceIssueTimestampMs = locators.value(5).toLongLong();
    record.createdMs = locators.value(6).toLongLong();
    snapshot->locatorExclusions.push_back(std::move(record));
  }
  return true;
}

bool canonicalizePersistedConfiguration(
  QSqlDatabase& database,
  QString* errorMessage)
{
  ProfileConfigurationSnapshot raw;
  if (!loadRowsFromDatabase(database, &raw, errorMessage))
  {
    return false;
  }
  ProfileConfigurationSnapshot canonical = raw;
  if (!canonicalizeSnapshotValues(&canonical, errorMessage))
  {
    return false;
  }

  qint64 revision = 0;
  QByteArray digest;
  qint64 updatedMs = 0;
  if (!loadMetadataFromDatabase(
        database, &revision, &digest, &updatedMs, nullptr, errorMessage))
  {
    return false;
  }
  if (digest != digestForSnapshot(raw))
  {
    setError(
      errorMessage,
      QStringLiteral("The profile-state configuration digest does not match its persisted rows."));
    return false;
  }
  if (canonical == raw)
  {
    return true;
  }
  if (revision >= std::numeric_limits<qint64>::max())
  {
    setError(errorMessage, QStringLiteral("The profile-state revision cannot advance further."));
    return false;
  }

  if (!execSql(database, QStringLiteral("DELETE FROM profile_locator_exclusions"), errorMessage)
      || !execSql(database, QStringLiteral("DELETE FROM profile_scopes"), errorMessage))
  {
    return false;
  }
  QSqlQuery scopeInsert(database);
  if (!scopeInsert.prepare(QStringLiteral(
        "INSERT INTO profile_scopes(scope_kind,path,enabled) VALUES (?,?,?)")))
  {
    setError(errorMessage, sqlError(scopeInsert, QStringLiteral("Failed to prepare profile scope canonicalization")));
    return false;
  }
  auto insertScopes = [&](const QVector<ProfileScopeRecord>& scopes, const ProfileScopeKind kind) {
    for (const ProfileScopeRecord& scope : scopes)
    {
      scopeInsert.bindValue(0, static_cast<int>(kind));
      scopeInsert.bindValue(1, scope.path);
      scopeInsert.bindValue(2, scope.enabled ? 1 : 0);
      if (!scopeInsert.exec())
      {
        setError(errorMessage, sqlError(scopeInsert, QStringLiteral("Failed to canonicalize profile scope")));
        return false;
      }
      scopeInsert.finish();
    }
    return true;
  };
  if (!insertScopes(canonical.includedScopes, ProfileScopeKind::Included)
      || !insertScopes(canonical.excludedScopes, ProfileScopeKind::Excluded))
  {
    return false;
  }

  QSqlQuery locatorInsert(database);
  if (!locatorInsert.prepare(QStringLiteral(
        "INSERT INTO profile_locator_exclusions(path,anchor_scope,source_cache_identity,"
        "source_issue_id,source_issue_operation,source_issue_timestamp_ms,created_ms) "
        "VALUES (?,?,COALESCE(?, X''),?,?,?,?)")))
  {
    setError(errorMessage, sqlError(locatorInsert, QStringLiteral("Failed to prepare locator canonicalization")));
    return false;
  }
  for (const ProfileLocatorExclusionRecord& exclusion : canonical.locatorExclusions)
  {
    locatorInsert.bindValue(0, exclusion.path);
    locatorInsert.bindValue(1, exclusion.anchorScope);
    locatorInsert.bindValue(2, exclusion.sourceCacheIdentity);
    locatorInsert.bindValue(3, exclusion.sourceIssueId);
    locatorInsert.bindValue(4, exclusion.sourceIssueOperation);
    locatorInsert.bindValue(5, exclusion.sourceIssueTimestampMs);
    locatorInsert.bindValue(6, exclusion.createdMs);
    if (!locatorInsert.exec())
    {
      setError(errorMessage, sqlError(locatorInsert, QStringLiteral("Failed to canonicalize locator exclusion")));
      return false;
    }
    locatorInsert.finish();
  }

  QSqlQuery metadata(database);
  if (!metadata.prepare(QStringLiteral(
        "UPDATE profile_metadata SET revision=?,config_digest=?,updated_ms=? WHERE singleton=1")))
  {
    setError(errorMessage, sqlError(metadata, QStringLiteral("Failed to prepare profile canonicalization metadata")));
    return false;
  }
  metadata.bindValue(0, revision + 1);
  metadata.bindValue(1, digestForSnapshot(canonical));
  metadata.bindValue(2, QDateTime::currentDateTimeUtc().toMSecsSinceEpoch());
  if (!metadata.exec() || metadata.numRowsAffected() != 1)
  {
    setError(errorMessage, sqlError(metadata, QStringLiteral("Failed to update profile canonicalization metadata")));
    return false;
  }
  return true;
}

bool loadCheckedSnapshotFromDatabase(
  QSqlDatabase& database,
  ProfileConfigurationSnapshot* snapshot,
  QString* errorMessage)
{
  if (!loadMetadataFromDatabase(
        database,
        &snapshot->revision,
        &snapshot->configurationDigest,
        &snapshot->updatedMs,
        &snapshot->provenance,
        errorMessage)
      || !loadRowsFromDatabase(database, snapshot, errorMessage)
      || !canonicalizeSnapshotValues(snapshot, errorMessage)
      || !validateSnapshotValues(*snapshot, errorMessage))
  {
    return false;
  }
  const QByteArray computed = digestForSnapshot(*snapshot);
  if (computed != snapshot->configurationDigest)
  {
    setError(errorMessage, QStringLiteral("The profile-state configuration digest does not match its rows."));
    return false;
  }
  return true;
}

bool validateDatabaseConnection(
  QSqlDatabase& database,
  ProfileStateHealth* health,
  QString* errorMessage)
{
  QSqlQuery version(database);
  if (!version.exec(QStringLiteral("PRAGMA user_version")) || !version.next())
  {
    setError(errorMessage, sqlError(version, QStringLiteral("Failed to read profile-state schema version")));
    return false;
  }
  const int schemaVersion = version.value(0).toInt();
  if (schemaVersion != kProfileStateSchemaVersion)
  {
    setError(
      errorMessage,
      QStringLiteral("The profile-state schema version %1 is not supported.").arg(schemaVersion));
    return false;
  }
  for (const QString& table :
       {QStringLiteral("profile_metadata"),
        QStringLiteral("profile_scopes"),
        QStringLiteral("profile_locator_exclusions")})
  {
    QString tableError;
    if (!tableExists(database, table, &tableError))
    {
      setError(
        errorMessage,
        tableError.isEmpty()
          ? QStringLiteral("The profile-state database is missing table '%1'.").arg(table)
          : tableError);
      return false;
    }
  }
  QSqlQuery quickCheck(database);
  quickCheck.setForwardOnly(true);
  if (!quickCheck.exec(QStringLiteral("PRAGMA quick_check")) || !quickCheck.next()
      || quickCheck.value(0).toString().compare(QStringLiteral("ok"), Qt::CaseInsensitive) != 0)
  {
    setError(errorMessage, sqlError(quickCheck, QStringLiteral("The profile-state database failed quick_check")));
    return false;
  }
  ProfileConfigurationSnapshot snapshot;
  if (!loadCheckedSnapshotFromDatabase(database, &snapshot, errorMessage))
  {
    return false;
  }
  if (health != nullptr)
  {
    health->ready = true;
    health->schemaVersion = schemaVersion;
    health->revision = snapshot.revision;
    health->configurationDigest = snapshot.configurationDigest;
    health->provenance = snapshot.provenance;
  }
  return true;
}

QString quoteSqlString(const QString& value)
{
  QString escaped = value;
  escaped.replace(QLatin1Char('\''), QStringLiteral("''"));
  return QStringLiteral("'%1'").arg(escaped);
}

bool parseNonNegativeInt64(const QJsonValue& value, qint64* result)
{
  if (!value.isString())
  {
    return false;
  }
  bool ok = false;
  const qint64 parsed = value.toString().toLongLong(&ok, 10);
  if (!ok || parsed < 0)
  {
    return false;
  }
  *result = parsed;
  return true;
}

}  // namespace

ProfileStateStore::ProfileStateStore()
  : m_databasePath(defaultDatabasePath())
{
}

ProfileStateStore::ProfileStateStore(QString databasePath)
  : m_databasePath(std::move(databasePath))
{
}

ProfileStateStore::~ProfileStateStore()
{
  close();
}

QString ProfileStateStore::defaultProfileDirectory()
{
  return appDataLocation(QStandardPaths::AppLocalDataLocation);
}

QString ProfileStateStore::defaultDatabasePath()
{
  const QString directory = defaultProfileDirectory();
  return directory.isEmpty() ? QString() : QDir(directory).filePath(kDatabaseFileName);
}

bool ProfileStateStore::open(QString* errorMessage)
{
  close();
  if (!isAbsoluteFilePath(m_databasePath))
  {
    setError(errorMessage, QStringLiteral("The profile-state database path must be an absolute file path."));
    return false;
  }
  m_databasePath = QDir::cleanPath(QFileInfo(m_databasePath).absoluteFilePath());
  const QString parent = QFileInfo(m_databasePath).absolutePath();
  if (!QDir().mkpath(parent))
  {
    setError(errorMessage, QStringLiteral("The profile-state database directory is unavailable."));
    return false;
  }
  m_createdOnOpen = false;
  if (!QFileInfo::exists(m_databasePath))
  {
    // Create the file atomically. If one appears between the existence check and NewOnly, treat it
    // as already there. Having valid profile tables doesn't make it trusted.
    QFile created(m_databasePath);
    if (created.open(QIODevice::WriteOnly | QIODevice::NewOnly))
    {
      created.close();
      m_createdOnOpen = true;
    }
    else if (!QFileInfo::exists(m_databasePath))
    {
      setError(errorMessage, QStringLiteral("The profile-state database file could not be created exclusively."));
      return false;
    }
  }
  m_connectionName =
    QStringLiteral("dedup_profile_state_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  m_database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
  m_database.setDatabaseName(m_databasePath);
  m_database.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
  if (!m_database.open())
  {
    setError(errorMessage, sqlError(m_database, QStringLiteral("Failed to open profile-state database")));
    close();
    return false;
  }
  if (!execSql(m_database, QStringLiteral("PRAGMA foreign_keys=ON"), errorMessage)
      || !execSql(m_database, QStringLiteral("PRAGMA busy_timeout=5000"), errorMessage)
      || !createSchema(errorMessage))
  {
    close();
    return false;
  }
  if (!bindOrVerifyPhysicalIdentity(errorMessage))
  {
    close();
    return false;
  }
#ifdef Q_OS_WIN
  // An older executable may have accepted a protected root into this profile. Remove those rows as
  // a revisioned configuration change before the caller can load the snapshot. Only the profile is
  // changed here. Cache maintenance handles the cache rows.
  ProfileConfigurationSnapshot loaded;
  QString snapshotError;
  if (!loadCheckedSnapshotFromDatabase(m_database, &loaded, &snapshotError))
  {
    setError(errorMessage, std::move(snapshotError));
    close();
    return false;
  }
  ProfileConfigurationSnapshot sanitized = loaded;
  absorbIntrinsicProtectedConfiguration(&sanitized);
  if (!(sanitized == loaded)
      && !replaceConfigurationInTransaction(
        sanitized, QStringLiteral("intrinsic-policy"), {}, 0, true, errorMessage))
  {
    close();
    return false;
  }
#endif
  return true;
}

void ProfileStateStore::close()
{
  if (m_connectionName.isEmpty())
  {
    return;
  }
  const QString connectionName = m_connectionName;
  if (m_database.isValid())
  {
    m_database.close();
  }
  m_database = QSqlDatabase();
  QSqlDatabase::removeDatabase(connectionName);
  m_connectionName.clear();
  m_createdOnOpen = false;
  m_databaseIdentity.clear();
  m_parentIdentity.clear();
  m_identityBound = false;
}

bool ProfileStateStore::isOpen() const noexcept
{
  return m_database.isValid() && m_database.isOpen();
}

bool ProfileStateStore::bindOrVerifyPhysicalIdentity(QString* errorMessage)
{
  if (!isOpen())
  {
    setError(errorMessage, QStringLiteral("The profile-state database is not open."));
    return false;
  }
  const auto currentIdentity = captureProfileObjectIdentity(m_databasePath, false);
  if (!currentIdentity)
  {
    setError(errorMessage, currentIdentity.error());
    return false;
  }
  const auto currentParentIdentity = captureProfileObjectIdentity(
    QFileInfo(m_databasePath).absolutePath(), true);
  if (!currentParentIdentity)
  {
    setError(errorMessage, currentParentIdentity.error());
    return false;
  }

  QSqlQuery metadata(m_database);
  if (!metadata.prepare(QStringLiteral(
        "SELECT database_locator,database_identity,parent_identity "
        "FROM profile_metadata WHERE singleton=1"))
      || !metadata.exec() || !metadata.next())
  {
    setError(errorMessage, sqlError(metadata, QStringLiteral("Failed to load profile database identity")));
    return false;
  }
  const QString storedLocator = metadata.value(0).toString();
  const QByteArray storedIdentity = metadata.value(1).toByteArray();
  const QByteArray storedParentIdentity = metadata.value(2).toByteArray();
  if (metadata.next())
  {
    setError(errorMessage, QStringLiteral("The profile database identity metadata is duplicated."));
    return false;
  }
  if (storedIdentity.isEmpty() && storedParentIdentity.isEmpty() && storedLocator.isEmpty())
  {
    // A start that died before this binding leaves an unbound file that was never initialized. It
    // has no configuration to protect, so bind it like a new one.
    QSqlQuery unused(m_database);
    const bool neverInitialized =
      unused.exec(QStringLiteral(
        "SELECT 1 FROM profile_metadata WHERE singleton=1 AND revision=0 AND initialization_state=0 "
        "AND NOT EXISTS(SELECT 1 FROM profile_scopes) "
        "AND NOT EXISTS(SELECT 1 FROM profile_locator_exclusions)"))
      && unused.next();
    unused.finish();
    if (!m_createdOnOpen && !neverInitialized)
    {
      setError(
        errorMessage,
        QStringLiteral(
          "The existing profile database has no trusted physical identity binding; "
          "implicit first binding is refused."));
      return false;
    }
    if (!m_database.transaction())
    {
      setError(errorMessage, sqlError(m_database, QStringLiteral("Failed to begin profile identity binding")));
      return false;
    }
    QSqlQuery bind(m_database);
    if (!bind.prepare(QStringLiteral(
          "UPDATE profile_metadata SET database_locator=?,database_identity=?,parent_identity=? "
          "WHERE singleton=1")))
    {
      setError(errorMessage, sqlError(bind, QStringLiteral("Failed to prepare profile identity binding")));
      m_database.rollback();
      return false;
    }
    bind.bindValue(0, m_databasePath);
    bind.bindValue(1, *currentIdentity);
    bind.bindValue(2, *currentParentIdentity);
    if (!bind.exec() || bind.numRowsAffected() != 1 || !m_database.commit())
    {
      setError(errorMessage, sqlError(bind, QStringLiteral("Failed to bind profile database identity")));
      m_database.rollback();
      return false;
    }
    m_databaseIdentity = *currentIdentity;
    m_parentIdentity = *currentParentIdentity;
    m_identityBound = true;
    return true;
  }
  if (storedIdentity.size() != kPhysicalIdentityBytes
      || storedParentIdentity.size() != kPhysicalIdentityBytes
      || storedLocator.isEmpty()
      || !samePath(storedLocator, m_databasePath))
  {
    setError(errorMessage, QStringLiteral("The profile database identity provenance is invalid."));
    return false;
  }
  if (storedIdentity != *currentIdentity || storedParentIdentity != *currentParentIdentity)
  {
    setError(
      errorMessage,
      QStringLiteral("The profile database was replaced or its containing location changed."));
    return false;
  }
  m_databaseIdentity = storedIdentity;
  m_parentIdentity = storedParentIdentity;
  m_identityBound = true;
  return true;
}

bool ProfileStateStore::verifyPhysicalIdentity(QString* errorMessage) const
{
  if (!isOpen())
  {
    setError(errorMessage, QStringLiteral("The profile-state database is not open."));
    return false;
  }
  if (!m_identityBound || m_databaseIdentity.size() != kPhysicalIdentityBytes
      || m_parentIdentity.size() != kPhysicalIdentityBytes)
  {
    setError(errorMessage, QStringLiteral("The profile database has no trusted physical identity."));
    return false;
  }
  const auto currentIdentity = captureProfileObjectIdentity(m_databasePath, false);
  const auto currentParentIdentity = captureProfileObjectIdentity(
    QFileInfo(m_databasePath).absolutePath(), true);
  if (!currentIdentity || !currentParentIdentity || *currentIdentity != m_databaseIdentity
      || *currentParentIdentity != m_parentIdentity)
  {
    setError(
      errorMessage,
      QStringLiteral("The profile database was replaced or its containing location changed."));
    return false;
  }
  return true;
}

QString ProfileStateStore::databasePath() const
{
  return m_databasePath;
}

ProfileStateHealth ProfileStateStore::health() const
{
  ProfileStateHealth result;
  result.databasePath = m_databasePath;
  result.exists = QFileInfo::exists(m_databasePath);
  result.created = m_createdOnOpen;
  result.identityBound = m_identityBound;
  result.identityVerified = m_identityBound;
  result.databaseIdentity = m_databaseIdentity;
  result.parentIdentity = m_parentIdentity;
  if (!isOpen())
  {
    result.errorMessage = QStringLiteral("The profile-state database is not open.");
    return result;
  }
  QString error;
  if (!verifyPhysicalIdentity(&error))
  {
    result.identityVerified = false;
    result.replacementDetected = true;
    result.errorMessage = error;
    return result;
  }
  if (!validateDatabaseConnection(const_cast<QSqlDatabase&>(m_database), &result, &error))
  {
    result.errorMessage = error;
    result.ready = false;
  }
  return result;
}

std::expected<ProfileConfigurationSnapshot, QString> ProfileStateStore::loadSnapshot() const
{
  if (!isOpen())
  {
    return std::unexpected(QStringLiteral("The profile-state database is not open."));
  }
  QString identityError;
  if (!verifyPhysicalIdentity(&identityError))
  {
    return std::unexpected(std::move(identityError));
  }
  ProfileConfigurationSnapshot snapshot;
  QString error;
  if (!loadCheckedSnapshotFromDatabase(const_cast<QSqlDatabase&>(m_database), &snapshot, &error))
  {
    return std::unexpected(std::move(error));
  }
  return snapshot;
}

std::expected<ProfileStateProvenance, QString> ProfileStateStore::loadProvenance() const
{
  if (!isOpen())
  {
    return std::unexpected(QStringLiteral("The profile-state database is not open."));
  }
  QString identityError;
  if (!verifyPhysicalIdentity(&identityError))
  {
    return std::unexpected(std::move(identityError));
  }
  Metadata metadata;
  ProfileStateProvenance provenance;
  QString error;
  if (!loadMetadataFromDatabase(
        const_cast<QSqlDatabase&>(m_database),
        &metadata.revision,
        &metadata.digest,
        &metadata.updatedMs,
        &provenance,
        &error))
  {
    return std::unexpected(std::move(error));
  }
  return provenance;
}

bool ProfileStateStore::initializeEmptyProfile(QString* errorMessage)
{
  if (!isOpen())
  {
    setError(errorMessage, QStringLiteral("The profile-state database is not open."));
    return false;
  }
  if (!verifyPhysicalIdentity(errorMessage))
  {
    return false;
  }
  return replaceConfigurationInTransaction(
    ProfileConfigurationSnapshot{},
    QStringLiteral("fresh"),
    {},
    0,
    true,
    errorMessage);
}

bool ProfileStateStore::createSchema(QString* errorMessage)
{
  QSqlQuery version(m_database);
  if (!version.exec(QStringLiteral("PRAGMA user_version")) || !version.next())
  {
    setError(errorMessage, sqlError(version, QStringLiteral("Failed to inspect profile-state schema version")));
    return false;
  }
  const int existingVersion = version.value(0).toInt();
  if (existingVersion > kProfileStateSchemaVersion)
  {
    setError(errorMessage, QStringLiteral("The profile-state schema is newer than this executable supports."));
    return false;
  }
  if (!m_database.transaction())
  {
    setError(errorMessage, sqlError(m_database, QStringLiteral("Failed to begin profile-state schema transaction")));
    return false;
  }
  bool success =
    execSql(
      m_database,
      QStringLiteral(
        "CREATE TABLE IF NOT EXISTS profile_metadata ("
        "singleton INTEGER PRIMARY KEY CHECK(singleton=1),"
        "schema_version INTEGER NOT NULL CHECK(schema_version=1),"
        "revision INTEGER NOT NULL CHECK(revision>=0),"
        "config_digest BLOB NOT NULL CHECK(typeof(config_digest)='blob' AND length(config_digest)=32),"
        "updated_ms INTEGER NOT NULL CHECK(updated_ms>=0),"
        "initialization_state INTEGER NOT NULL DEFAULT 0 CHECK(initialization_state IN (0,1)),"
        "initialization_origin TEXT NOT NULL DEFAULT 'new' CHECK(initialization_origin<>''),"
        "source_cache_identity BLOB NOT NULL DEFAULT X'' "
        "CHECK(typeof(source_cache_identity)='blob' AND length(source_cache_identity)<=1048576),"
        "source_schema_version INTEGER NOT NULL DEFAULT 0 CHECK(source_schema_version>=0),"
        "initialized_ms INTEGER NOT NULL DEFAULT 0 CHECK(initialized_ms>=0),"
        "database_locator TEXT NOT NULL DEFAULT '' CHECK(length(database_locator)<=32768),"
        "database_identity BLOB NOT NULL DEFAULT X'' "
        "CHECK(typeof(database_identity)='blob' AND (length(database_identity)=0 OR length(database_identity)=24)),"
        "parent_identity BLOB NOT NULL DEFAULT X'' "
        "CHECK(typeof(parent_identity)='blob' AND (length(parent_identity)=0 OR length(parent_identity)=24))"
        ")"),
      errorMessage)
    && execSql(
      m_database,
      QStringLiteral(
        "CREATE TABLE IF NOT EXISTS profile_scopes ("
        "scope_kind INTEGER NOT NULL CHECK(scope_kind IN (0,1)),"
        "path TEXT NOT NULL CHECK(path<>''),"
        "enabled INTEGER NOT NULL CHECK(enabled IN (0,1)),"
        "PRIMARY KEY(scope_kind,path)"
        ") WITHOUT ROWID"),
      errorMessage)
    && execSql(
      m_database,
      QStringLiteral(
        "CREATE TABLE IF NOT EXISTS profile_locator_exclusions ("
        "path TEXT PRIMARY KEY CHECK(path<>''),"
        "anchor_scope TEXT NOT NULL CHECK(anchor_scope<>''),"
        "source_cache_identity BLOB NOT NULL DEFAULT X'' "
        "CHECK(typeof(source_cache_identity)='blob' AND length(source_cache_identity)<=1048576),"
        "source_issue_id INTEGER NOT NULL DEFAULT 0 CHECK(source_issue_id>=0),"
        "source_issue_operation TEXT NOT NULL DEFAULT '',"
        "source_issue_timestamp_ms INTEGER NOT NULL DEFAULT 0 CHECK(source_issue_timestamp_ms>=0),"
        "created_ms INTEGER NOT NULL CHECK(created_ms>=0)"
        ")"),
      errorMessage)
    && execSql(
      m_database,
      QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_profile_scopes_enabled "
        "ON profile_scopes(scope_kind,enabled,path)"),
      errorMessage)
    && execSql(
      m_database,
      QStringLiteral(
        "CREATE INDEX IF NOT EXISTS idx_profile_locator_exclusions_anchor "
        "ON profile_locator_exclusions(anchor_scope,path)"),
      errorMessage);
  if (success && existingVersion == 0)
  {
    success = execSql(m_database, QStringLiteral("PRAGMA user_version=1"), errorMessage);
  }
  ProfileConfigurationSnapshot empty;
  const QByteArray emptyDigest = digestForSnapshot(empty);
  if (success)
  {
    QSqlQuery metadata(m_database);
    if (!metadata.prepare(QStringLiteral(
          "INSERT OR IGNORE INTO profile_metadata "
          "(singleton,schema_version,revision,config_digest,updated_ms) VALUES (1,1,0,?,0)")))
    {
      setError(errorMessage, sqlError(metadata, QStringLiteral("Failed to prepare profile-state metadata")));
      success = false;
    }
    else
    {
      metadata.bindValue(0, emptyDigest);
      if (!metadata.exec())
      {
        setError(errorMessage, sqlError(metadata, QStringLiteral("Failed to initialize profile-state metadata")));
        success = false;
      }
    }
  }
  if (success)
  {
    // Profile paths are a security boundary, so rewrite saved rows to the shared Windows spelling
    // in this same schema transaction. Invalid syntax or conflicting duplicates abort the open and
    // roll back.
    success = canonicalizePersistedConfiguration(m_database, errorMessage);
  }
  if (success && !m_database.commit())
  {
    setError(errorMessage, sqlError(m_database, QStringLiteral("Failed to commit profile-state schema")));
    success = false;
  }
  if (!success)
  {
    m_database.rollback();
  }
  return success;
}

QByteArray ProfileStateStore::configurationDigest(const ProfileConfigurationSnapshot& snapshot)
{
  return digestForSnapshot(snapshot);
}

bool ProfileStateStore::loadMetadata(Metadata* metadata, QString* errorMessage) const
{
  return loadMetadataFromDatabase(
    const_cast<QSqlDatabase&>(m_database),
    &metadata->revision,
    &metadata->digest,
    &metadata->updatedMs,
    nullptr,
    errorMessage);
}

bool ProfileStateStore::loadRows(
  ProfileConfigurationSnapshot* snapshot,
  QString* errorMessage,
  const bool verifyMetadata) const
{
  if (!loadRowsFromDatabase(const_cast<QSqlDatabase&>(m_database), snapshot, errorMessage))
  {
    return false;
  }
  if (!canonicalizeSnapshotValues(snapshot, errorMessage))
  {
    return false;
  }
  if (!validateSnapshotValues(*snapshot, errorMessage))
  {
    return false;
  }
  if (verifyMetadata)
  {
    Metadata metadata;
    if (!loadMetadata(&metadata, errorMessage))
    {
      return false;
    }
    snapshot->revision = metadata.revision;
    snapshot->configurationDigest = metadata.digest;
    snapshot->updatedMs = metadata.updatedMs;
    if (digestForSnapshot(*snapshot) != metadata.digest)
    {
      setError(errorMessage, QStringLiteral("The profile-state configuration digest does not match its rows."));
      return false;
    }
  }
  return true;
}

bool ProfileStateStore::storeRevisionAndDigest(
  const ProfileConfigurationSnapshot& snapshot,
  const qint64 previousRevision,
  const QString& initializationOrigin,
  const QByteArray& sourceCacheIdentity,
  const int sourceSchemaVersion,
  QString* errorMessage)
{
  const QByteArray digest = digestForSnapshot(snapshot);
  if (previousRevision >= std::numeric_limits<qint64>::max())
  {
    setError(errorMessage, QStringLiteral("The profile-state revision cannot advance further."));
    return false;
  }
  QSqlQuery update(m_database);
  if (!update.prepare(QStringLiteral(
        "UPDATE profile_metadata SET schema_version=1, revision=?, config_digest=?, updated_ms=?, "
        "initialization_state=1, "
        "initialization_origin=CASE WHEN initialized_ms=0 THEN ? ELSE initialization_origin END, "
        "source_cache_identity=CASE WHEN initialized_ms=0 THEN COALESCE(?, X'') "
        "ELSE source_cache_identity END, "
        "source_schema_version=CASE WHEN initialized_ms=0 THEN ? ELSE source_schema_version END, "
        "initialized_ms=CASE WHEN initialized_ms=0 THEN ? ELSE initialized_ms END "
        "WHERE singleton=1")))
  {
    setError(errorMessage, sqlError(update, QStringLiteral("Failed to prepare profile-state revision update")));
    return false;
  }
  update.bindValue(0, previousRevision + 1);
  update.bindValue(1, digest);
  const qint64 now = QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
  update.bindValue(2, now);
  update.bindValue(3, initializationOrigin);
  update.bindValue(4, sourceCacheIdentity);
  update.bindValue(5, sourceSchemaVersion);
  update.bindValue(6, now);
  if (!update.exec() || update.numRowsAffected() != 1)
  {
    setError(errorMessage, sqlError(update, QStringLiteral("Failed to update profile-state revision")));
    return false;
  }
  return true;
}

bool ProfileStateStore::validateSnapshot(
  const ProfileConfigurationSnapshot& snapshot,
  QString* errorMessage) const
{
  return validateSnapshotValues(snapshot, errorMessage);
}

bool ProfileStateStore::replaceConfigurationInTransaction(
  const ProfileConfigurationSnapshot& desired,
  const QString& initializationOrigin,
  const QByteArray& sourceCacheIdentity,
  const int sourceSchemaVersion,
  const bool /*replaceExisting*/,
  QString* errorMessage)
{
  if (!verifyPhysicalIdentity(errorMessage))
  {
    return false;
  }
  ProfileConfigurationSnapshot canonicalDesired = desired;
  QString validationError;
  if (!canonicalizeSnapshotValues(&canonicalDesired, &validationError)
      || !validateSnapshot(canonicalDesired, &validationError))
  {
    setError(errorMessage, std::move(validationError));
    return false;
  }
  // Protected Windows roots are built-in policy, so drop saved or imported entries for them in this
  // transaction. They never show up or take part in a scan. Nested folders with the same names are
  // left alone.
  absorbIntrinsicProtectedConfiguration(&canonicalDesired);
  ProfileConfigurationSnapshot current;
  if (!loadCheckedSnapshotFromDatabase(m_database, &current, errorMessage))
  {
    return false;
  }
  if (sameConfigurationIdentity(canonicalDesired, current)
      && current.provenance.state == ProfileInitializationState::Initialized)
  {
    return true;
  }
  if (!m_database.transaction())
  {
    setError(errorMessage, sqlError(m_database, QStringLiteral("Failed to begin profile-state update")));
    return false;
  }
  bool success =
    execSql(m_database, QStringLiteral("DELETE FROM profile_locator_exclusions"), errorMessage)
    && execSql(m_database, QStringLiteral("DELETE FROM profile_scopes"), errorMessage);
  QSqlQuery scopeInsert(m_database);
  if (success
      && !scopeInsert.prepare(QStringLiteral(
        "INSERT INTO profile_scopes(scope_kind,path,enabled) VALUES (?,?,?)")))
  {
    setError(errorMessage, sqlError(scopeInsert, QStringLiteral("Failed to prepare profile scope insertion")));
    success = false;
  }
  auto insertScopes = [&](const QVector<ProfileScopeRecord>& scopes, const ProfileScopeKind kind) {
    for (const ProfileScopeRecord& scope : scopes)
    {
      scopeInsert.bindValue(0, static_cast<int>(kind));
      scopeInsert.bindValue(1, scope.path);
      scopeInsert.bindValue(2, scope.enabled ? 1 : 0);
      if (!scopeInsert.exec())
      {
        setError(errorMessage, sqlError(scopeInsert, QStringLiteral("Failed to insert profile scope")));
        return false;
      }
      scopeInsert.finish();
    }
    return true;
  };
   success = success && insertScopes(canonicalDesired.includedScopes, ProfileScopeKind::Included)
            && insertScopes(canonicalDesired.excludedScopes, ProfileScopeKind::Excluded);

  QSqlQuery locatorInsert(m_database);
  if (success
      && !locatorInsert.prepare(QStringLiteral(
        "INSERT INTO profile_locator_exclusions(path,anchor_scope,source_cache_identity,"
        "source_issue_id,source_issue_operation,source_issue_timestamp_ms,created_ms) "
        "VALUES (?,?,COALESCE(?, X''),?,?,?,?)")))
  {
    setError(errorMessage, sqlError(locatorInsert, QStringLiteral("Failed to prepare locator-exclusion insertion")));
    success = false;
  }
  if (success)
  {
    for (const ProfileLocatorExclusionRecord& exclusion : canonicalDesired.locatorExclusions)
    {
      locatorInsert.bindValue(0, exclusion.path);
      locatorInsert.bindValue(1, exclusion.anchorScope);
      locatorInsert.bindValue(2, exclusion.sourceCacheIdentity);
      locatorInsert.bindValue(3, exclusion.sourceIssueId);
      locatorInsert.bindValue(4, exclusion.sourceIssueOperation);
      locatorInsert.bindValue(5, exclusion.sourceIssueTimestampMs);
      locatorInsert.bindValue(6, exclusion.createdMs);
      if (!locatorInsert.exec())
      {
        setError(errorMessage, sqlError(locatorInsert, QStringLiteral("Failed to insert locator exclusion")));
        success = false;
        break;
      }
      locatorInsert.finish();
    }
  }
  if (success)
  {
    success = storeRevisionAndDigest(
      canonicalDesired,
      current.revision,
      initializationOrigin,
      sourceCacheIdentity,
      sourceSchemaVersion,
      errorMessage);
  }
  if (success && !verifyPhysicalIdentity(errorMessage))
  {
    success = false;
  }
  if (success && !m_database.commit())
  {
    setError(errorMessage, sqlError(m_database, QStringLiteral("Failed to commit profile-state update")));
    success = false;
  }
  if (!success)
  {
    m_database.rollback();
  }
  return success;
}

bool ProfileStateStore::replaceConfiguration(
  const QVector<ProfileScopeRecord>& includedScopes,
  const QVector<ProfileScopeRecord>& excludedScopes,
  const QVector<ProfileLocatorExclusionRecord>& locatorExclusions,
  QString* errorMessage)
{
  if (!isOpen())
  {
    setError(errorMessage, QStringLiteral("The profile-state database is not open."));
    return false;
  }
  ProfileConfigurationSnapshot desired;
  desired.includedScopes = includedScopes;
  desired.excludedScopes = excludedScopes;
  desired.locatorExclusions = locatorExclusions;
  return replaceConfigurationInTransaction(
    desired,
    QStringLiteral("configuration"),
    {},
    0,
    true,
    errorMessage);
}

bool ProfileStateStore::setScopeEnabled(
  const ProfileScopeKind kind,
  const QString& path,
  const bool enabled,
  QString* errorMessage)
{
  if (!isOpen())
  {
    setError(errorMessage, QStringLiteral("The profile-state database is not open."));
    return false;
  }
  auto loaded = loadSnapshot();
  if (!loaded)
  {
    setError(errorMessage, loaded.error());
    return false;
  }
  QVector<ProfileScopeRecord>& scopes =
    kind == ProfileScopeKind::Included ? loaded->includedScopes : loaded->excludedScopes;
  const auto canonical = canonicalWindowsPath(
    path,
    kind == ProfileScopeKind::Included ? QStringLiteral("included scope")
                                       : QStringLiteral("excluded scope"));
  if (!canonical)
  {
    setError(errorMessage, canonical.error());
    return false;
  }
  const QString key = canonicalIdentityKey(*canonical);
  const auto it = std::find_if(scopes.begin(), scopes.end(), [&key](const auto& scope) {
    return canonicalIdentityKey(scope.path) == key;
  });
  if (it == scopes.end())
  {
    setError(errorMessage, QStringLiteral("The requested profile scope is not configured."));
    return false;
  }
  if (it->enabled == enabled)
  {
    return true;
  }
  it->enabled = enabled;
  return replaceConfiguration(
    loaded->includedScopes,
    loaded->excludedScopes,
    loaded->locatorExclusions,
    errorMessage);
}

bool ProfileStateStore::addLocatorExclusion(
  const ProfileLocatorExclusionRecord& exclusion,
  QString* errorMessage)
{
  if (!isOpen())
  {
    setError(errorMessage, QStringLiteral("The profile-state database is not open."));
    return false;
  }
  auto loaded = loadSnapshot();
  if (!loaded)
  {
    setError(errorMessage, loaded.error());
    return false;
  }
  QString validationError;
  ProfileLocatorExclusionRecord canonicalExclusion = exclusion;
  const auto canonicalPath = canonicalWindowsPath(
    exclusion.path, QStringLiteral("locator exclusion"));
  const auto canonicalAnchor = canonicalWindowsPath(
    exclusion.anchorScope, QStringLiteral("locator anchor scope"));
  if (!canonicalPath || !canonicalAnchor)
  {
    setError(errorMessage, !canonicalPath ? canonicalPath.error() : canonicalAnchor.error());
    return false;
  }
  canonicalExclusion.path = *canonicalPath;
  canonicalExclusion.anchorScope = *canonicalAnchor;
  if (canonicalExclusion.sourceIssueId < 0 || canonicalExclusion.sourceIssueTimestampMs < 0
      || canonicalExclusion.createdMs < 0
      || canonicalExclusion.sourceCacheIdentity.size() > kMaximumProvenanceBytes)
  {
    setError(errorMessage, QStringLiteral("The locator exclusion is invalid."));
    return false;
  }
  auto it = std::find_if(
    loaded->locatorExclusions.begin(),
    loaded->locatorExclusions.end(),
    [&canonicalExclusion](const auto& value) {
      return canonicalIdentityKey(value.path) == canonicalIdentityKey(canonicalExclusion.path);
    });
  if (it == loaded->locatorExclusions.end())
  {
    loaded->locatorExclusions.push_back(canonicalExclusion);
  }
  else
  {
    *it = canonicalExclusion;
  }
  return replaceConfiguration(
    loaded->includedScopes,
    loaded->excludedScopes,
    loaded->locatorExclusions,
    &validationError)
      ? true
      : (setError(errorMessage, std::move(validationError)), false);
}

bool ProfileStateStore::removeLocatorExclusion(const QString& path, QString* errorMessage)
{
  if (!isOpen())
  {
    setError(errorMessage, QStringLiteral("The profile-state database is not open."));
    return false;
  }
  auto loaded = loadSnapshot();
  if (!loaded)
  {
    setError(errorMessage, loaded.error());
    return false;
  }
  const auto canonical = canonicalWindowsPath(path, QStringLiteral("locator exclusion"));
  if (!canonical)
  {
    setError(errorMessage, canonical.error());
    return false;
  }
  const QString key = canonicalIdentityKey(*canonical);
  const auto it = std::remove_if(
    loaded->locatorExclusions.begin(),
    loaded->locatorExclusions.end(),
    [&key](const auto& exclusion) { return canonicalIdentityKey(exclusion.path) == key; });
  if (it == loaded->locatorExclusions.end())
  {
    return true;
  }
  loaded->locatorExclusions.erase(it, loaded->locatorExclusions.end());
  return replaceConfiguration(
    loaded->includedScopes,
    loaded->excludedScopes,
    loaded->locatorExclusions,
    errorMessage);
}

bool ProfileStateStore::exportConfiguration(
  const QString& destinationPath,
  QString* errorMessage) const
{
  if (!isOpen())
  {
    setError(errorMessage, QStringLiteral("The profile-state database is not open."));
    return false;
  }
  if (!verifyPhysicalIdentity(errorMessage))
  {
    return false;
  }
  if (!isAbsoluteFilePath(destinationPath) || samePath(destinationPath, m_databasePath))
  {
    setError(errorMessage, QStringLiteral("The profile export path is invalid."));
    return false;
  }
  const auto loaded = loadSnapshot();
  if (!loaded)
  {
    setError(errorMessage, loaded.error());
    return false;
  }
  QJsonObject root;
  root.insert(QStringLiteral("format"), kExportFormat);
  root.insert(QStringLiteral("schemaVersion"), kProfileStateSchemaVersion);
  root.insert(QStringLiteral("revision"), QString::number(loaded->revision));
  root.insert(QStringLiteral("updatedMs"), QString::number(loaded->updatedMs));
  root.insert(QStringLiteral("configurationDigest"), QString::fromLatin1(loaded->configurationDigest.toHex()));
  auto scopeArray = [](const QVector<ProfileScopeRecord>& scopes) {
    QJsonArray array;
    for (const ProfileScopeRecord& scope : scopes)
    {
      QJsonObject object;
      object.insert(QStringLiteral("path"), scope.path);
      object.insert(QStringLiteral("enabled"), scope.enabled);
      array.append(object);
    }
    return array;
  };
  root.insert(QStringLiteral("includedScopes"), scopeArray(loaded->includedScopes));
  root.insert(QStringLiteral("excludedScopes"), scopeArray(loaded->excludedScopes));
  QJsonArray locatorArray;
  for (const ProfileLocatorExclusionRecord& exclusion : loaded->locatorExclusions)
  {
    QJsonObject object;
    object.insert(QStringLiteral("path"), exclusion.path);
    object.insert(QStringLiteral("anchorScope"), exclusion.anchorScope);
    object.insert(QStringLiteral("sourceCacheIdentity"), QString::fromLatin1(exclusion.sourceCacheIdentity.toHex()));
    object.insert(QStringLiteral("sourceIssueId"), QString::number(exclusion.sourceIssueId));
    object.insert(QStringLiteral("sourceIssueOperation"), exclusion.sourceIssueOperation);
    object.insert(QStringLiteral("sourceIssueTimestampMs"), QString::number(exclusion.sourceIssueTimestampMs));
    object.insert(QStringLiteral("createdMs"), QString::number(exclusion.createdMs));
    locatorArray.append(object);
  }
  root.insert(QStringLiteral("locatorExclusions"), locatorArray);
  const QFileInfo destinationInfo(destinationPath);
  if (!QDir().mkpath(destinationInfo.absolutePath()))
  {
    setError(errorMessage, QStringLiteral("The profile export directory is unavailable."));
    return false;
  }
  QSaveFile file(destinationPath);
  if (!file.open(QIODevice::WriteOnly))
  {
    setError(errorMessage, QStringLiteral("The profile export file cannot be opened."));
    return false;
  }
  const QByteArray serialized = QJsonDocument(root).toJson(QJsonDocument::Indented);
  if (serialized.size() > kMaximumExportBytes || file.write(serialized) != serialized.size()
      || !file.commit())
  {
    setError(errorMessage, QStringLiteral("The profile export could not be written atomically."));
    return false;
  }
  return true;
}

bool ProfileStateStore::importConfiguration(
  const QString& sourcePath,
  const bool replaceExisting,
  QString* errorMessage)
{
  if (!isOpen())
  {
    setError(errorMessage, QStringLiteral("The profile-state database is not open."));
    return false;
  }
  if (!isAbsoluteFilePath(sourcePath) || samePath(sourcePath, m_databasePath))
  {
    setError(errorMessage, QStringLiteral("The profile import path is invalid."));
    return false;
  }
  QFile file(sourcePath);
  if (!file.open(QIODevice::ReadOnly) || file.size() > kMaximumExportBytes)
  {
    setError(errorMessage, QStringLiteral("The profile import file cannot be read safely."));
    return false;
  }
  const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
  if (!document.isObject())
  {
    setError(errorMessage, QStringLiteral("The profile import is not a JSON object."));
    return false;
  }
  const QJsonObject root = document.object();
  if (root.value(QStringLiteral("format")).toString() != kExportFormat
      || root.value(QStringLiteral("schemaVersion")).toInt(-1) != kProfileStateSchemaVersion)
  {
    setError(errorMessage, QStringLiteral("The profile import format or schema version is unsupported."));
    return false;
  }
  ProfileConfigurationSnapshot desired;
  auto parseScopes = [&](const QString& key, QVector<ProfileScopeRecord>* target) {
    const QJsonValue value = root.value(key);
    if (!value.isArray() || value.toArray().size() > kMaximumScopeRows)
    {
      return false;
    }
    for (const QJsonValue& item : value.toArray())
    {
      if (!item.isObject() || !item.toObject().value(QStringLiteral("path")).isString()
          || !item.toObject().value(QStringLiteral("enabled")).isBool())
      {
        return false;
      }
      target->push_back({
        item.toObject().value(QStringLiteral("path")).toString(),
        item.toObject().value(QStringLiteral("enabled")).toBool()});
    }
    return true;
  };
  if (!parseScopes(QStringLiteral("includedScopes"), &desired.includedScopes)
      || !parseScopes(QStringLiteral("excludedScopes"), &desired.excludedScopes))
  {
    setError(errorMessage, QStringLiteral("The profile import contains invalid scope rows."));
    return false;
  }
  const QJsonValue locatorValue = root.value(QStringLiteral("locatorExclusions"));
  if (!locatorValue.isArray() || locatorValue.toArray().size() > kMaximumLocatorRows)
  {
    setError(errorMessage, QStringLiteral("The profile import contains invalid locator rows."));
    return false;
  }
  for (const QJsonValue& item : locatorValue.toArray())
  {
    if (!item.isObject())
    {
      setError(errorMessage, QStringLiteral("The profile import contains an invalid locator row."));
      return false;
    }
    const QJsonObject object = item.toObject();
    ProfileLocatorExclusionRecord exclusion;
    exclusion.path = object.value(QStringLiteral("path")).toString();
    exclusion.anchorScope = object.value(QStringLiteral("anchorScope")).toString();
    const QString identityHex = object.value(QStringLiteral("sourceCacheIdentity")).toString();
    if (identityHex.size() % 2 != 0)
    {
      setError(errorMessage, QStringLiteral("The profile import contains an invalid cache identity."));
      return false;
    }
    exclusion.sourceCacheIdentity = QByteArray::fromHex(identityHex.toLatin1());
    if (!parseNonNegativeInt64(object.value(QStringLiteral("sourceIssueId")), &exclusion.sourceIssueId)
        || !parseNonNegativeInt64(
          object.value(QStringLiteral("sourceIssueTimestampMs")), &exclusion.sourceIssueTimestampMs)
        || !parseNonNegativeInt64(object.value(QStringLiteral("createdMs")), &exclusion.createdMs)
        || !object.value(QStringLiteral("sourceIssueOperation")).isString())
    {
      setError(errorMessage, QStringLiteral("The profile import contains invalid locator provenance."));
      return false;
    }
    exclusion.sourceIssueOperation = object.value(QStringLiteral("sourceIssueOperation")).toString();
    desired.locatorExclusions.push_back(std::move(exclusion));
  }
  QString validationError;
  if (!canonicalizeSnapshotValues(&desired, &validationError)
      || !validateSnapshot(desired, &validationError)
      || root.value(QStringLiteral("configurationDigest")).toString().isEmpty()
      || QByteArray::fromHex(root.value(QStringLiteral("configurationDigest")).toString().toLatin1())
           != digestForSnapshot(desired))
  {
    setError(errorMessage, validationError.isEmpty()
                             ? QStringLiteral("The profile import digest is invalid.")
                             : validationError);
    return false;
  }
  const auto current = loadSnapshot();
  if (!current)
  {
    setError(errorMessage, current.error());
    return false;
  }
  if (!replaceExisting
      && (current->provenance.state == ProfileInitializationState::Initialized
          || !current->isEmpty()))
  {
    setError(errorMessage, QStringLiteral("The profile already contains configuration; explicit replacement is required."));
    return false;
  }
  return replaceConfigurationInTransaction(
    desired,
    QStringLiteral("backup-import"),
    {},
    0,
    true,
    errorMessage);
}

bool ProfileStateStore::backupDatabase(
  const QString& destinationPath,
  QString* errorMessage) const
{
  if (!isOpen())
  {
    setError(errorMessage, QStringLiteral("The profile-state database is not open."));
    return false;
  }
  if (!verifyPhysicalIdentity(errorMessage))
  {
    return false;
  }
  if (!isAbsoluteFilePath(destinationPath) || samePath(destinationPath, m_databasePath)
      || QFileInfo::exists(destinationPath))
  {
    setError(errorMessage, QStringLiteral("The profile backup path is invalid or already exists."));
    return false;
  }
  const QFileInfo destinationInfo(destinationPath);
  if (!QDir().mkpath(destinationInfo.absolutePath()))
  {
    setError(errorMessage, QStringLiteral("The profile backup directory is unavailable."));
    return false;
  }
  const QString temporaryPath = QDir(destinationInfo.absolutePath()).filePath(
    QStringLiteral(".profile-backup-%1.sqlite").arg(QUuid::createUuid().toString(QUuid::Id128)));
  if (QFileInfo::exists(temporaryPath))
  {
    setError(errorMessage, QStringLiteral("The temporary profile backup path cannot be prepared."));
    return false;
  }
  QSqlQuery vacuum(const_cast<QSqlDatabase&>(m_database));
  if (!vacuum.exec(QStringLiteral("VACUUM INTO %1").arg(quoteSqlString(temporaryPath))))
  {
    QFile::remove(temporaryPath);
    setError(errorMessage, sqlError(vacuum, QStringLiteral("Failed to create profile backup")));
    return false;
  }
  if (!verifyPhysicalIdentity(errorMessage))
  {
    QFile::remove(temporaryPath);
    return false;
  }
  QString validationError;
  if (!validateDatabaseFile(temporaryPath, nullptr, &validationError))
  {
    QFile::remove(temporaryPath);
    setError(errorMessage, std::move(validationError));
    return false;
  }
  if (!QFile::rename(temporaryPath, destinationPath))
  {
    QFile::remove(temporaryPath);
    setError(errorMessage, QStringLiteral("The validated profile backup could not be published."));
    return false;
  }
  if (!validateDatabaseFile(destinationPath, nullptr, &validationError))
  {
    setError(errorMessage, std::move(validationError));
    return false;
  }
  return true;
}

bool ProfileStateStore::validateDatabaseFile(
  const QString& databasePath,
  ProfileStateHealth* health,
  QString* errorMessage)
{
  if (!isAbsoluteFilePath(databasePath) || !QFileInfo(databasePath).isFile())
  {
    setError(errorMessage, QStringLiteral("The profile database file does not exist."));
    return false;
  }
  const QString connectionName =
    QStringLiteral("dedup_profile_validate_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  QSqlDatabase database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
  database.setDatabaseName(databasePath);
  database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"));
  if (!database.open())
  {
    setError(errorMessage, sqlError(database, QStringLiteral("Failed to open profile database for validation")));
    database = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName);
    return false;
  }
  ProfileStateHealth localHealth;
  localHealth.databasePath = databasePath;
  localHealth.exists = true;
  const bool valid = validateDatabaseConnection(database, &localHealth, errorMessage);
  database.close();
  database = QSqlDatabase();
  QSqlDatabase::removeDatabase(connectionName);
  if (valid && health != nullptr)
  {
    *health = localHealth;
    health->databasePath = databasePath;
    health->exists = true;
  }
  return valid;
}

}  // namespace dedup
