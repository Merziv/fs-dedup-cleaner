#pragma once

#include "FileIdentity.h"
#include "OperationHandleBudget.h"
#include "WindowsLocator.h"

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QtGlobal>
#include <bit>
#include <cstring>
#include <expected>
#include <filesystem>
#include <memory>
#include <utility>

namespace dedup {

class ScopeAuthorizationSnapshot;
class AuthorizedPath;

class AuthorizedDirectoryProof final
{
public:
  AuthorizedDirectoryProof(const AuthorizedDirectoryProof&) = delete;
  AuthorizedDirectoryProof& operator=(const AuthorizedDirectoryProof&) = delete;
  AuthorizedDirectoryProof(AuthorizedDirectoryProof&&) noexcept = default;
  AuthorizedDirectoryProof& operator=(AuthorizedDirectoryProof&&) noexcept = delete;

  [[nodiscard]] const std::filesystem::path& relativePath() const noexcept
  {
    return m_relativePath;
  }
  [[nodiscard]] const InspectedFile& openedDirectory() const noexcept
  {
    return m_openedDirectory;
  }
  [[nodiscard]] quint64 authorizationEpoch() const noexcept
  {
    return m_authorizationEpoch;
  }
  [[nodiscard]] qsizetype scopeIndex() const noexcept
  {
    return m_scopeIndex;
  }
  [[nodiscard]] qsizetype retainedHandleReservation() const noexcept
  {
    return m_retainedHandleReservation.count();
  }

private:
  AuthorizedDirectoryProof(
    std::filesystem::path relativePath,
    InspectedFile openedDirectory,
    std::shared_ptr<const ScopeAuthorizationSnapshot> authorizationSnapshot,
    OperationHandleBudget::Lease retainedHandleReservation,
    const quint64 authorizationEpoch,
    const qsizetype scopeIndex)
    : m_relativePath(std::move(relativePath))
    , m_authorizationSnapshot(std::move(authorizationSnapshot))
    , m_retainedHandleReservation(std::move(retainedHandleReservation))
    , m_openedDirectory(std::move(openedDirectory))
    , m_authorizationEpoch(authorizationEpoch)
    , m_scopeIndex(scopeIndex)
  {}

  friend std::expected<AuthorizedDirectoryProof, FileIdentityError>
    openAuthorizedDirectoryProof(
      const ScopeAuthorizationSnapshot& snapshot,
      qsizetype scopeIndex,
      const std::filesystem::path& relativePath,
      OperationHandleBudget::Lease retainedHandleReservation);
  friend std::expected<AuthorizedPath, FileIdentityError> openAuthorizedPathForRead(
    const ScopeAuthorizationSnapshot& snapshot,
    const AuthorizedDirectoryProof& directoryProof,
    const std::filesystem::path& relativePath,
    OperationHandleBudget::Lease retainedHandleReservation,
    FileContentLeaseMode contentLeaseMode);

  std::filesystem::path m_relativePath;
  std::shared_ptr<const ScopeAuthorizationSnapshot> m_authorizationSnapshot;
  // Declared before m_openedDirectory so handles close before their budget is
  // released.
  OperationHandleBudget::Lease m_retainedHandleReservation;
  InspectedFile m_openedDirectory;
  quint64 m_authorizationEpoch = 0;
  qsizetype m_scopeIndex = -1;
};

class AuthorizedPath final
{
public:
  AuthorizedPath(const AuthorizedPath&) = delete;
  AuthorizedPath& operator=(const AuthorizedPath&) = delete;
  AuthorizedPath(AuthorizedPath&&) noexcept = default;
  AuthorizedPath& operator=(AuthorizedPath&&) noexcept = delete;

  [[nodiscard]] const QString& locator() const noexcept
  {
    return m_locator.lexical();
  }
  [[nodiscard]] const NormalizedLocator& normalizedLocator() const noexcept
  {
    return m_locator;
  }
  [[nodiscard]] const std::filesystem::path& relativePath() const noexcept
  {
    return m_relativePath;
  }
  [[nodiscard]] const InspectedFile& openedFile() const noexcept
  {
    return m_openedFile;
  }
  [[nodiscard]] const InspectedFile& owningScope() const noexcept
  {
    return *m_owningScope;
  }
  [[nodiscard]] const PhysicalFileIdentity& openedIdentity() const noexcept
  {
    return m_openedIdentity;
  }
  [[nodiscard]] const PhysicalFileIdentity& owningScopeIdentity() const noexcept
  {
    return m_owningScopeIdentity;
  }
  [[nodiscard]] const std::vector<PhysicalFileIdentity>& openedAncestorIdentities() const noexcept
  {
    return m_openedFile.ancestorIdentities;
  }
  [[nodiscard]] PhysicalIdentityResult queryOpenedFileIdentity() const
  {
    return queryPhysicalFileHandle(m_openedFile);
  }
  [[nodiscard]] PhysicalFileSeekResult rewindOpenedFile()
  {
    return rewindPhysicalFileHandle(m_openedFile);
  }
  [[nodiscard]] PhysicalFileReadResult readOpenedFile(std::span<std::byte> buffer)
  {
    return readPhysicalFileHandle(m_openedFile, buffer);
  }
  [[nodiscard]] PhysicalFileHandleResult duplicateOpenedFileHandle() const
  {
    return duplicatePhysicalFileHandle(m_openedFile);
  }
  [[nodiscard]] TrashCapability trashCapability() const noexcept
  {
    return m_trashCapability;
  }
  [[nodiscard]] quint64 authorizationEpoch() const noexcept
  {
    return m_authorizationEpoch;
  }
  [[nodiscard]] qsizetype scopeIndex() const noexcept
  {
    return m_scopeIndex;
  }
  [[nodiscard]] qsizetype retainedHandleReservation() const noexcept
  {
    return m_retainedHandleReservation.count();
  }
  [[nodiscard]] FileContentLeaseMode contentLeaseMode() const noexcept
  {
    return m_openedFile.contentLeaseMode;
  }

private:
  AuthorizedPath(
    NormalizedLocator locator,
    std::filesystem::path relativePath,
    InspectedFile openedFile,
    std::shared_ptr<const ScopeAuthorizationSnapshot> authorizationSnapshot,
    std::shared_ptr<const InspectedFile> owningScope,
    OperationHandleBudget::Lease retainedHandleReservation,
    const TrashCapability trashCapability,
    const quint64 authorizationEpoch,
    const qsizetype scopeIndex,
    const FileContentLeaseMode contentLeaseMode)
    : m_locator(std::move(locator))
    , m_relativePath(std::move(relativePath))
    , m_openedIdentity(openedFile.identity)
    , m_owningScopeIdentity(owningScope->identity)
    , m_authorizationSnapshot(std::move(authorizationSnapshot))
    , m_owningScope(std::move(owningScope))
    , m_retainedHandleReservation(std::move(retainedHandleReservation))
    , m_openedFile(std::move(openedFile))
    , m_trashCapability(trashCapability)
    , m_authorizationEpoch(authorizationEpoch)
    , m_scopeIndex(scopeIndex)
  {
    m_openedFile.contentLeaseMode = contentLeaseMode;
  }

  friend std::expected<AuthorizedPath, FileIdentityError> openAuthorizedPathForRead(
    const ScopeAuthorizationSnapshot& snapshot,
    qsizetype scopeIndex,
    const std::filesystem::path& relativePath,
    OperationHandleBudget::Lease retainedHandleReservation,
    FileContentLeaseMode contentLeaseMode);
  friend std::expected<AuthorizedPath, FileIdentityError> openAuthorizedPathForRead(
    const ScopeAuthorizationSnapshot& snapshot,
    const AuthorizedDirectoryProof& directoryProof,
    const std::filesystem::path& relativePath,
    OperationHandleBudget::Lease retainedHandleReservation,
    FileContentLeaseMode contentLeaseMode);
  friend bool authorizedPathMatchesSnapshot(
    const AuthorizedPath& path, const ScopeAuthorizationSnapshot& snapshot) noexcept;
  NormalizedLocator m_locator;
  std::filesystem::path m_relativePath;
  PhysicalFileIdentity m_openedIdentity;
  PhysicalFileIdentity m_owningScopeIdentity;
  std::shared_ptr<const ScopeAuthorizationSnapshot> m_authorizationSnapshot;
  std::shared_ptr<const InspectedFile> m_owningScope;
  // Declared before m_openedFile so the native handles close before their
  // exact reservation is released during destruction.
  OperationHandleBudget::Lease m_retainedHandleReservation;
  InspectedFile m_openedFile;
  TrashCapability m_trashCapability{TrashCapability::ScanOnly};
  quint64 m_authorizationEpoch = 0;
  qsizetype m_scopeIndex = -1;
};

inline qint64 unsignedIdentityValueToSqlInteger(std::uint64_t value) noexcept
{
  static_assert(sizeof(qint64) == sizeof(value));
  return std::bit_cast<qint64>(value);
}

inline std::uint64_t unsignedIdentityValueFromSqlInteger(qint64 value) noexcept
{
  static_assert(sizeof(value) == sizeof(std::uint64_t));
  return std::bit_cast<std::uint64_t>(value);
}

inline QByteArray volumeSerialBytes(std::uint64_t value)
{
  QByteArray bytes(static_cast<qsizetype>(sizeof(value)), Qt::Uninitialized);
  std::memcpy(bytes.data(), &value, sizeof(value));
  return bytes;
}

inline bool volumeSerialFromBytes(const QByteArray& bytes, std::uint64_t* value)
{
  if (value == nullptr || bytes.size() != static_cast<qsizetype>(sizeof(*value)))
  {
    return false;
  }
  std::memcpy(value, bytes.constData(), sizeof(*value));
  return true;
}

inline std::filesystem::path nativePath(const QString& path)
{
#ifdef Q_OS_WIN
  return std::filesystem::path(path.toStdWString());
#else
  return std::filesystem::path(path.toStdString());
#endif
}

inline QByteArray fileIdBytes(const FileId128& fileId)
{
  QByteArray bytes(static_cast<qsizetype>(fileId.size()), Qt::Uninitialized);
  std::memcpy(bytes.data(), fileId.data(), fileId.size());
  return bytes;
}

inline bool fileIdFromBytes(const QByteArray& bytes, FileId128* fileId)
{
  if (fileId == nullptr || bytes.size() != static_cast<qsizetype>(fileId->size()))
  {
    return false;
  }
  std::memcpy(fileId->data(), bytes.constData(), fileId->size());
  return true;
}

inline QString physicalIdentityKey(const PhysicalFileIdentity& identity)
{
  return QString::number(identity.volumeSerial, 16) + QLatin1Char(':')
         + QString::fromLatin1(fileIdBytes(identity.fileId).toHex());
}

inline QString finalPathString(const PhysicalFileIdentity& identity)
{
#ifdef Q_OS_WIN
  return QString::fromStdWString(identity.finalNormalizedPath.native());
#else
  return QString::fromStdString(identity.finalNormalizedPath.string());
#endif
}

inline QString fileIdentityErrorCodeLabel(const FileIdentityErrorCode code)
{
  switch (code)
  {
    case FileIdentityErrorCode::UnsupportedPlatform: return QStringLiteral("unsupported-platform");
    case FileIdentityErrorCode::InvalidPath: return QStringLiteral("invalid-path");
    case FileIdentityErrorCode::UnsupportedPathSyntax: return QStringLiteral("unsupported-path-syntax");
    case FileIdentityErrorCode::PathNotFound: return QStringLiteral("path-not-found");
    case FileIdentityErrorCode::NativeApiUnavailable: return QStringLiteral("native-api-unavailable");
    case FileIdentityErrorCode::OpenFailed: return QStringLiteral("open-failed");
    case FileIdentityErrorCode::MetadataQueryFailed: return QStringLiteral("metadata-query-failed");
    case FileIdentityErrorCode::FinalPathQueryFailed: return QStringLiteral("final-path-query-failed");
    case FileIdentityErrorCode::UnauthorizedReparsePoint: return QStringLiteral("unauthorized-reparse-point");
    case FileIdentityErrorCode::UnexpectedObjectType: return QStringLiteral("unexpected-object-type");
    case FileIdentityErrorCode::PathChangedDuringInspection: return QStringLiteral("path-changed-during-inspection");
    case FileIdentityErrorCode::SeekFailed: return QStringLiteral("seek-failed");
    case FileIdentityErrorCode::ReadFailed: return QStringLiteral("read-failed");
    case FileIdentityErrorCode::RenameFailed: return QStringLiteral("rename-failed");
    case FileIdentityErrorCode::RemoveFailed: return QStringLiteral("remove-failed");
    case FileIdentityErrorCode::PathChangedAfterMutation: return QStringLiteral("path-changed-after-mutation");
  }
  return QStringLiteral("unknown");
}

inline QString fileIdentityOperationLabel(const FileIdentityOperation operation)
{
  switch (operation)
  {
    case FileIdentityOperation::None: return QStringLiteral("none");
    case FileIdentityOperation::NormalizePath: return QStringLiteral("normalize-path");
    case FileIdentityOperation::LoadNativeApi: return QStringLiteral("load-native-api");
    case FileIdentityOperation::OpenRoot: return QStringLiteral("open-root");
    case FileIdentityOperation::OpenComponent: return QStringLiteral("open-component");
    case FileIdentityOperation::QueryAttributesAndTag: return QStringLiteral("query-attributes");
    case FileIdentityOperation::QueryFileId: return QStringLiteral("query-file-id");
    case FileIdentityOperation::QueryBasicInfo: return QStringLiteral("query-basic-info");
    case FileIdentityOperation::QueryStandardInfo: return QStringLiteral("query-standard-info");
    case FileIdentityOperation::QueryFinalPath: return QStringLiteral("query-final-path");
    case FileIdentityOperation::OpenRelative: return QStringLiteral("open-relative");
    case FileIdentityOperation::SeekContent: return QStringLiteral("seek-content");
    case FileIdentityOperation::ReadContent: return QStringLiteral("read-content");
    case FileIdentityOperation::OpenForMutation: return QStringLiteral("open-for-mutation");
    case FileIdentityOperation::RenameByHandle: return QStringLiteral("rename-by-handle");
    case FileIdentityOperation::RemoveByHandle: return QStringLiteral("remove-by-handle");
  }
  return QStringLiteral("unknown");
}

inline QString nativeErrorDomainLabel(const NativeErrorDomain domain)
{
  switch (domain)
  {
    case NativeErrorDomain::None: return QStringLiteral("none");
    case NativeErrorDomain::Win32: return QStringLiteral("win32");
    case NativeErrorDomain::NtStatus: return QStringLiteral("ntstatus");
  }
  return QStringLiteral("unknown");
}

inline QString fileIdentityErrorDescription(const FileIdentityError& error)
{
  QString description = QStringLiteral("Directory traversal proof failed: code=%1 operation=%2")
                           .arg(fileIdentityErrorCodeLabel(error.code),
                                fileIdentityOperationLabel(error.operation));
  if (error.nativeErrorDomain != NativeErrorDomain::None || error.nativeError != 0U)
  {
    description += QStringLiteral(" native_domain=%1 native_error=%2")
                     .arg(nativeErrorDomainLabel(error.nativeErrorDomain))
                     .arg(error.nativeError);
  }
  if (error.reparseTag.has_value())
  {
    description += QStringLiteral(" reparse_tag=%1").arg(*error.reparseTag);
  }
  if (!error.path.empty())
  {
#ifdef Q_OS_WIN
    description += QStringLiteral(" path=%1").arg(QString::fromStdWString(error.path.native()));
#else
    description += QStringLiteral(" path=%1").arg(QString::fromStdString(error.path.string()));
#endif
  }
  return description.left(2048);
}

}  // namespace dedup
