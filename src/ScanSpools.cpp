#include "ScanSpools.h"

#include "Diagnostics.h"
#include "PathUtils.h"

#include <QtCore/QByteArray>
#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDataStream>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QFuture>
#include <QtCore/QHash>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMutexLocker>
#include <QtCore/QPromise>
#include <QtCore/QRegularExpression>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
#include <QtCore/QStorageInfo>
#include <QtCore/QTemporaryFile>
#include <QtCore/QThread>
#include <QtCore/QUuid>
#include <QtCore/QWaitCondition>
#include <QtGui/QImageReader>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <cmath>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include <qt_windows.h>
#include <bcrypt.h>
#include <fcntl.h>
#include <io.h>
#include <winternl.h>
#include <cerrno>
#include <csignal>

#ifdef Q_OS_WIN
#include <qt_windows.h>

#include <winternl.h>
#elif defined(Q_OS_UNIX)
#include <cerrno>
#include <csignal>
#endif

namespace scan_internal {
namespace {

constexpr auto kEligibilitySpoolPrefix = "fsdc-scan-eligibility";
constexpr auto kIdentitySpoolPrefix = "fsdc-scan-identities";
constexpr auto kCleanupSchedulePrefix = "fsdc-scan-schedule";
constexpr auto kDeduplicateSchedulePrefix = "fsdc-scan-fifo";

#ifdef Q_OS_WIN
using NtCreateFileFunction = NTSTATUS(NTAPI*)(
  PHANDLE,
  ACCESS_MASK,
  POBJECT_ATTRIBUTES,
  PIO_STATUS_BLOCK,
  PLARGE_INTEGER,
  ULONG,
  ULONG,
  ULONG,
  ULONG,
  PVOID,
  ULONG);
using RtlNtStatusToDosErrorFunction = ULONG(NTAPI*)(NTSTATUS);

struct ScanSpoolNativeApi final
{
  NtCreateFileFunction createFile = nullptr;
  RtlNtStatusToDosErrorFunction statusToDosError = nullptr;
};

[[nodiscard]] const ScanSpoolNativeApi& scanSpoolNativeApi() noexcept
{
  static const ScanSpoolNativeApi api = [] {
    ScanSpoolNativeApi loaded;
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll != nullptr)
    {
      loaded.createFile =
        reinterpret_cast<NtCreateFileFunction>(GetProcAddress(ntdll, "NtCreateFile"));
      loaded.statusToDosError = reinterpret_cast<RtlNtStatusToDosErrorFunction>(
        GetProcAddress(ntdll, "RtlNtStatusToDosError"));
    }
    return loaded;
  }();
  return api;
}

[[nodiscard]] DWORD scanSpoolErrorFromStatus(const NTSTATUS status) noexcept
{
  const ScanSpoolNativeApi& api = scanSpoolNativeApi();
  return api.statusToDosError != nullptr ? api.statusToDosError(status)
                                         : static_cast<DWORD>(status);
}

void setPrivateScanSpoolError(QString* target, QString message)
{
  if (target != nullptr)
  {
    *target = std::move(message);
  }
}

[[nodiscard]] QString normalizedWindowsPathForComparison(QString path)
{
  path = QDir::toNativeSeparators(path);
  if (path.startsWith(QStringLiteral("\\\\?\\UNC\\"), Qt::CaseInsensitive))
  {
    path = QStringLiteral("\\\\") + path.sliced(8);
  }
  else if (path.startsWith(QStringLiteral("\\\\?\\"), Qt::CaseInsensitive))
  {
    path.remove(0, 4);
  }
  return QDir::cleanPath(QDir::fromNativeSeparators(path)).toCaseFolded();
}

[[nodiscard]] QString absoluteWindowsPath(const QString& path)
{
  const QString nativePath = QDir::toNativeSeparators(path);
  const DWORD required =
    GetFullPathNameW(reinterpret_cast<LPCWSTR>(nativePath.utf16()), 0U, nullptr, nullptr);
  if (required == 0U)
  {
    return {};
  }
  std::vector<wchar_t> buffer(static_cast<std::size_t>(required) + 1U);
  const DWORD written = GetFullPathNameW(
    reinterpret_cast<LPCWSTR>(nativePath.utf16()),
    static_cast<DWORD>(buffer.size()),
    buffer.data(),
    nullptr);
  if (written == 0U || written >= buffer.size())
  {
    return {};
  }

  const DWORD longRequired = GetLongPathNameW(buffer.data(), nullptr, 0U);
  if (longRequired != 0U)
  {
    std::vector<wchar_t> longBuffer(static_cast<std::size_t>(longRequired) + 1U);
    const DWORD longWritten =
      GetLongPathNameW(buffer.data(), longBuffer.data(), static_cast<DWORD>(longBuffer.size()));
    if (longWritten != 0U && longWritten < longBuffer.size())
    {
      return QString::fromWCharArray(longBuffer.data(), static_cast<qsizetype>(longWritten));
    }
  }
  return QString::fromWCharArray(buffer.data(), static_cast<qsizetype>(written));
}

[[nodiscard]] QString finalWindowsPathForHandle(const HANDLE handle)
{
  constexpr DWORD kFinalPathFlags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
  const DWORD required = GetFinalPathNameByHandleW(handle, nullptr, 0U, kFinalPathFlags);
  if (required == 0U)
  {
    return {};
  }
  std::vector<wchar_t> buffer(static_cast<std::size_t>(required) + 1U);
  const DWORD written = GetFinalPathNameByHandleW(
    handle, buffer.data(), static_cast<DWORD>(buffer.size()), kFinalPathFlags);
  if (written == 0U || written >= buffer.size())
  {
    return {};
  }
  return QString::fromWCharArray(buffer.data(), static_cast<qsizetype>(written));
}

struct ScanSpoolCaseSensitiveDirectoryInfo final
{
  ULONG flags = 0U;
};

[[nodiscard]] bool
  scanSpoolDirectoryCaseSensitivity(const HANDLE handle, bool& caseSensitive) noexcept
{
  constexpr FILE_INFO_BY_HANDLE_CLASS kFileCaseSensitiveInfo =
    static_cast<FILE_INFO_BY_HANDLE_CLASS>(23);
  constexpr ULONG kCaseSensitiveDirectoryFlag = 0x00000001U;
  ScanSpoolCaseSensitiveDirectoryInfo information{};
  if (
    GetFileInformationByHandleEx(handle, kFileCaseSensitiveInfo, &information, sizeof(information))
    != FALSE)
  {
    caseSensitive = (information.flags & kCaseSensitiveDirectoryFlag) != 0U;
    return true;
  }

  const DWORD error = GetLastError();
  if (
    error != ERROR_INVALID_PARAMETER && error != ERROR_INVALID_FUNCTION
    && error != ERROR_NOT_SUPPORTED)
  {
    return false;
  }
  DWORD fileSystemFlags = 0U;
  if (
    GetVolumeInformationByHandleW(
      handle, nullptr, 0U, nullptr, nullptr, &fileSystemFlags, nullptr, 0U)
    == FALSE)
  {
    return false;
  }
  if ((fileSystemFlags & FILE_CASE_SENSITIVE_SEARCH) != 0U)
  {
    return false;
  }
  caseSensitive = false;
  return true;
}

[[nodiscard]] bool acceptedScanSpoolLeafName(const QString& fileName) noexcept
{
  return !fileName.isEmpty()
         && fileName.size()
              <= static_cast<qsizetype>(std::numeric_limits<USHORT>::max() / sizeof(wchar_t))
         && !fileName.contains(QLatin1Char('/')) && !fileName.contains(QLatin1Char('\\'))
         && !fileName.contains(QChar::Null) && fileName != QStringLiteral(".")
         && fileName != QStringLiteral("..");
}

[[nodiscard]] RelativeScanSpoolOpenResult openRelativeScanSpool(
  const ValidatedScanSpoolDirectory& directory,
  const QString& fileName,
  const ACCESS_MASK desiredAccess,
  const ULONG shareAccess,
  const ULONG createDisposition,
  const ULONG fileAttributes,
  const ULONG createOptions,
  PSECURITY_DESCRIPTOR securityDescriptor = nullptr)
{
  const ScanSpoolNativeApi& api = scanSpoolNativeApi();
  if (api.createFile == nullptr || !acceptedScanSpoolLeafName(fileName))
  {
    return {
      INVALID_HANDLE_VALUE,
      static_cast<DWORD>(
        api.createFile == nullptr ? ERROR_CALL_NOT_IMPLEMENTED : ERROR_INVALID_NAME)};
  }

  const std::wstring nativeName = fileName.toStdWString();
  UNICODE_STRING name{};
  name.Length = static_cast<USHORT>(nativeName.size() * sizeof(wchar_t));
  name.MaximumLength = name.Length;
  name.Buffer = const_cast<PWSTR>(nativeName.data());
  OBJECT_ATTRIBUTES attributes{};
  attributes.Length = sizeof(attributes);
  attributes.RootDirectory = directory.handle();
  attributes.ObjectName = &name;
  attributes.Attributes = directory.objectAttributes();
  attributes.SecurityDescriptor = securityDescriptor;

  IO_STATUS_BLOCK ioStatus{};
  HANDLE handle = INVALID_HANDLE_VALUE;
  const NTSTATUS status = api.createFile(
    &handle,
    desiredAccess | SYNCHRONIZE,
    &attributes,
    &ioStatus,
    nullptr,
    fileAttributes,
    shareAccess,
    createDisposition,
    createOptions | FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT | FILE_OPEN_FOR_BACKUP_INTENT
      | FILE_SYNCHRONOUS_IO_NONALERT,
    nullptr,
    0U);
  if (status < 0 || handle == nullptr || handle == INVALID_HANDLE_VALUE)
  {
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE)
    {
      static_cast<void>(CloseHandle(handle));
    }
    return {INVALID_HANDLE_VALUE, scanSpoolErrorFromStatus(status)};
  }
  return {handle, ERROR_SUCCESS};
}

[[nodiscard]] bool regularNonReparseFile(const HANDLE handle) noexcept
{
  FILE_ATTRIBUTE_TAG_INFO attributes{};
  return GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes, sizeof(attributes))
           != FALSE
         && (attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
              == 0U;
}

#endif

QString ownedSpoolTemplate(const QLatin1StringView prefix, const QLatin1StringView suffix)
{
  return QDir(QDir::tempPath())
    .filePath(QStringLiteral("%1-p%2-XXXXXX.%3")
                .arg(prefix)
                .arg(QCoreApplication::applicationPid())
                .arg(suffix));
}

#ifndef Q_OS_WIN
bool processOwnerIsAlive(const quint64 processId)
{
  if (processId == 0U)
  {
    return true;
  }
#if defined(Q_OS_UNIX)
  if (processId > static_cast<quint64>(std::numeric_limits<pid_t>::max()))
  {
    return true;
  }
  const pid_t nativeProcessId = static_cast<pid_t>(processId);
  return ::kill(nativeProcessId, 0) == 0 || errno == EPERM;
#else
  return true;
#endif
}
#endif

#ifdef Q_OS_WIN
[[nodiscard]] RelativeScanSpoolOpenResult openExclusiveRegularSpool(
  const ValidatedScanSpoolDirectory& directory,
  const QString& fileName,
  const FILE_ID_128* expectedFileId = nullptr)
{
  RelativeScanSpoolOpenResult opened = openRelativeScanSpool(
    directory, fileName, DELETE | FILE_READ_ATTRIBUTES, 0U, FILE_OPEN, 0U, 0U);
  if (opened.handle == INVALID_HANDLE_VALUE)
  {
    return opened;
  }
  if (!regularNonReparseFile(opened.handle))
  {
    static_cast<void>(CloseHandle(opened.handle));
    return {INVALID_HANDLE_VALUE, ERROR_INVALID_DATA};
  }
  if (expectedFileId != nullptr)
  {
    FILE_ID_INFO identity{};
    if (
      GetFileInformationByHandleEx(opened.handle, FileIdInfo, &identity, sizeof(identity)) == FALSE
      || identity.VolumeSerialNumber != directory.volumeSerial()
      || std::memcmp(&identity.FileId, expectedFileId, sizeof(identity.FileId)) != 0)
    {
      static_cast<void>(CloseHandle(opened.handle));
      return {INVALID_HANDLE_VALUE, ERROR_INVALID_DATA};
    }
  }
  return opened;
}
#endif

bool removeStaleSpoolWithExclusiveOwnership(
#ifdef Q_OS_WIN
  const ValidatedScanSpoolDirectory& directory,
  const QString& fileName,
  const FILE_ID_128* expectedFileId = nullptr
#else
  const QString& path
#endif
)
{
#ifdef Q_OS_WIN
  const RelativeScanSpoolOpenResult opened =
    openExclusiveRegularSpool(directory, fileName, expectedFileId);
  if (opened.handle == INVALID_HANDLE_VALUE)
  {
    return false;
  }
  FILE_DISPOSITION_INFO disposition{};
  disposition.DeleteFile = TRUE;
  const bool deleted = SetFileInformationByHandle(
                         opened.handle, FileDispositionInfo, &disposition, sizeof(disposition))
                       != FALSE;
  static_cast<void>(CloseHandle(opened.handle));
  return deleted;
#else
  QFile file(path);
  if (!file.open(QIODevice::ReadWrite))
  {
    return false;
  }
  file.close();
  return QFile::remove(path);
#endif
}

bool removeStaleSpoolSetMemberWithExclusiveOwnership(
#ifdef Q_OS_WIN
  const ValidatedScanSpoolDirectory& directory,
  const QString& fileName,
  const FILE_ID_128* expectedFileId = nullptr
#else
  const QString& path
#endif
)
{
#ifdef Q_OS_WIN
  QString mainDatabaseName;
  static const std::array<QString, 3> sidecarSuffixes{
    QStringLiteral("-journal"),
    QStringLiteral("-wal"),
    QStringLiteral("-shm"),
  };
  for (const QString& suffix : sidecarSuffixes)
  {
    if (fileName.endsWith(suffix))
    {
      mainDatabaseName = fileName.first(fileName.size() - suffix.size());
      break;
    }
  }
  if (mainDatabaseName.isEmpty())
  {
    return removeStaleSpoolWithExclusiveOwnership(directory, fileName, expectedFileId);
  }
  if (!mainDatabaseName.endsWith(QStringLiteral(".sqlite")))
  {
    return false;
  }

  HANDLE mainDatabase = INVALID_HANDLE_VALUE;
  const RelativeScanSpoolOpenResult mainOpened =
    openExclusiveRegularSpool(directory, mainDatabaseName);
  if (mainOpened.handle != INVALID_HANDLE_VALUE)
  {
    mainDatabase = mainOpened.handle;
  }
  else if (mainOpened.error != ERROR_FILE_NOT_FOUND && mainOpened.error != ERROR_PATH_NOT_FOUND)
  {
    return false;
  }
  const bool removed = removeStaleSpoolWithExclusiveOwnership(directory, fileName, expectedFileId);
  if (mainDatabase != INVALID_HANDLE_VALUE)
  {
    static_cast<void>(CloseHandle(mainDatabase));
  }
  return removed;
#else
  return removeStaleSpoolWithExclusiveOwnership(path);
#endif
}

// Replaying the disk-backed eligibility spool still needs exact physical-file
// alias collapse. Keep that state on disk too: the 24-byte key contains the
// full-width volume serial and 128-bit file ID, and SQLite enforces both the
// uniqueness and a hard page-count ceiling.
constexpr int kPhysicalIdentityKeyBytes = 24;

}  // namespace

#ifdef Q_OS_WIN

ValidatedScanSpoolDirectory::~ValidatedScanSpoolDirectory()
{
  reset();
}

bool ValidatedScanSpoolDirectory::open(
  QString* errorMessage,
  const ScanSpoolDirectoryOpenMode mode)
{
  reset();
  m_path = QDir::cleanPath(QDir::tempPath());
  if (mode == ScanSpoolDirectoryOpenMode::RetainNamespaceLease)
  {
    constexpr std::size_t kMaximumNamespaceHandles = 64U;
    auto lease = dedup::inspectPhysicalDirectoryForNamespaceLease(
      dedup::nativePath(m_path), kMaximumNamespaceHandles);
    if (!lease)
    {
      const bool reparseRejected =
        lease.error().code == dedup::FileIdentityErrorCode::UnauthorizedReparsePoint;
      const QString leaseDiagnostic = QStringLiteral("code=%1 operation=%2 domain=%3 native=%4")
                                        .arg(static_cast<int>(lease.error().code))
                                        .arg(static_cast<int>(lease.error().operation))
                                        .arg(static_cast<int>(lease.error().nativeErrorDomain))
                                        .arg(lease.error().nativeError);
      setPrivateScanSpoolError(
        errorMessage,
        reparseRejected
          ? QStringLiteral(
              "The private scan-spool directory has a reparse point or substituted ancestor.")
          : QStringLiteral("Cannot lock the private scan-spool namespace (%1).")
              .arg(leaseDiagnostic));
      reset();
      return false;
    }
    m_lease = std::move(*lease);
  }
  else
  {
    const QString nativePath = QDir::toNativeSeparators(m_path);
    m_handle = CreateFileW(
      reinterpret_cast<LPCWSTR>(nativePath.utf16()),
      FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr,
      OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr);
    if (m_handle == INVALID_HANDLE_VALUE)
    {
      setPrivateScanSpoolError(
        errorMessage,
        QStringLiteral("Cannot open the private scan-spool directory: %1").arg(GetLastError()));
      reset();
      return false;
    }
  }

  FILE_ATTRIBUTE_TAG_INFO attributes{};
  FILE_ID_INFO identity{};
  if (
    GetFileInformationByHandleEx(handle(), FileAttributeTagInfo, &attributes, sizeof(attributes))
      == FALSE
    || (attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U
    || (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U
    || GetFileInformationByHandleEx(handle(), FileIdInfo, &identity, sizeof(identity)) == FALSE)
  {
    setPrivateScanSpoolError(
      errorMessage,
      QStringLiteral("The private scan-spool directory is unavailable or is a reparse point."));
    reset();
    return false;
  }

  const QString lexicalPath = absoluteWindowsPath(m_path);
  const QString finalPath = finalWindowsPathForHandle(handle());
  if (
    lexicalPath.isEmpty() || finalPath.isEmpty()
    || normalizedWindowsPathForComparison(lexicalPath)
         != normalizedWindowsPathForComparison(finalPath))
  {
    setPrivateScanSpoolError(
      errorMessage,
      QStringLiteral(
        "The private scan-spool directory has a reparse point or substituted ancestor."));
    reset();
    return false;
  }

  bool caseSensitive = false;
  if (!scanSpoolDirectoryCaseSensitivity(handle(), caseSensitive))
  {
    setPrivateScanSpoolError(
      errorMessage, QStringLiteral("Cannot validate private scan-spool name lookup semantics."));
    reset();
    return false;
  }
  m_objectAttributes = caseSensitive ? 0U : OBJ_CASE_INSENSITIVE;
  m_identity = identity;
  return true;
}

void ValidatedScanSpoolDirectory::reset() noexcept
{
  if (m_handle != INVALID_HANDLE_VALUE)
  {
    static_cast<void>(CloseHandle(m_handle));
  }
  m_handle = INVALID_HANDLE_VALUE;
  m_lease = {};
  m_path.clear();
  m_objectAttributes = 0U;
  m_identity = {};
}

HANDLE ValidatedScanSpoolDirectory::handle() const noexcept
{
  static_assert(sizeof(HANDLE) == sizeof(dedup::NativeFileHandle::native_handle_type));
  return m_lease.handle.valid() ? std::bit_cast<HANDLE>(m_lease.handle.get()) : m_handle;
}

const QString& ValidatedScanSpoolDirectory::path() const noexcept
{
  return m_path;
}

ULONG ValidatedScanSpoolDirectory::objectAttributes() const noexcept
{
  return m_objectAttributes;
}

ULONGLONG ValidatedScanSpoolDirectory::volumeSerial() const noexcept
{
  return m_identity.VolumeSerialNumber;
}

qsizetype ValidatedScanSpoolDirectory::handleCount() const noexcept
{
  return m_lease.handle.valid() ? dedup::nativeHandleCount(m_lease)
                                : (m_handle != INVALID_HANDLE_VALUE ? 1 : 0);
}

PrivateScanSpoolHandle::~PrivateScanSpoolHandle()
{
  reset();
}

bool PrivateScanSpoolHandle::create(
  const QLatin1StringView prefix,
  const QLatin1StringView suffix,
  const DWORD desiredAccess,
  const DWORD shareMode,
  const DWORD fileFlags,
  const qsizetype externalHandlesAfterCreate,
  const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
  const std::atomic_bool* cancellationToken,
  QString* errorMessage,
  const std::function<void()>& afterNamespaceLeaseForTesting,
  const std::function<void(qsizetype)>& observeNamespaceHandlesForTesting)
{
  reset();
  constexpr qsizetype kMaximumNamespaceHandles = 64;
  const qsizetype namespaceHandles =
    dedup::absolutePathHandleReservation(QStringView(QDir::cleanPath(QDir::tempPath())));
  if (
    !handleBudget || namespaceHandles <= 0 || namespaceHandles > kMaximumNamespaceHandles
    || externalHandlesAfterCreate < 0
    || externalHandlesAfterCreate > dedup::OperationHandleBudget::MaximumHandles - 1
    || namespaceHandles
         > dedup::OperationHandleBudget::MaximumHandles - 1 - externalHandlesAfterCreate)
  {
    setError(errorMessage, QStringLiteral("Private scan-spool handle admission is invalid."));
    return false;
  }
  const qsizetype totalHandleReservation = namespaceHandles + 1 + externalHandlesAfterCreate;
  if (cancellationToken != nullptr && cancellationToken->load(std::memory_order_acquire))
  {
    setError(errorMessage, QStringLiteral("Private scan-spool creation was cancelled."));
    return false;
  }
  dedup::OperationHandleBudget::AcquireResult namespaceAdmission =
    handleBudget->tryAcquire(totalHandleReservation);
  if (!namespaceAdmission)
  {
    setError(
      errorMessage,
      QStringLiteral("Private scan-spool handle admission failed (%1).")
        .arg(static_cast<int>(namespaceAdmission.outcome)));
    return false;
  }
  m_namespaceHandleReservation = std::move(namespaceAdmission.lease);
  if (!m_directory.open(errorMessage, ScanSpoolDirectoryOpenMode::RetainNamespaceLease))
  {
    m_namespaceHandleReservation.release();
    return false;
  }
  const qsizetype exactNamespaceHandles = m_directory.handleCount();
  if (
    exactNamespaceHandles != namespaceHandles
    || m_namespaceHandleReservation.count()
         != exactNamespaceHandles + 1 + externalHandlesAfterCreate)
  {
    setError(errorMessage, QStringLiteral("Private scan-spool handle accounting diverged."));
    reset();
    return false;
  }
  if (observeNamespaceHandlesForTesting)
  {
    observeNamespaceHandlesForTesting(exactNamespaceHandles);
  }
  if (afterNamespaceLeaseForTesting)
  {
    afterNamespaceLeaseForTesting();
  }

  HANDLE token = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot inspect the current user for a private scan spool: %1")
        .arg(GetLastError()));
    return false;
  }
  const auto tokenGuard = qScopeGuard([&]() {
    if (token != nullptr)
    {
      static_cast<void>(CloseHandle(token));
    }
  });

  DWORD tokenBytes = 0;
  static_cast<void>(GetTokenInformation(token, TokenUser, nullptr, 0, &tokenBytes));
  if (tokenBytes == 0 || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot size the current-user identity for a private scan spool: %1")
        .arg(GetLastError()));
    return false;
  }
  QByteArray tokenStorage(static_cast<qsizetype>(tokenBytes), Qt::Uninitialized);
  if (
    GetTokenInformation(token, TokenUser, tokenStorage.data(), tokenBytes, &tokenBytes) == FALSE)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot read the current-user identity for a private scan spool: %1")
        .arg(GetLastError()));
    return false;
  }
  const auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(tokenStorage.constData());
  if (tokenUser->User.Sid == nullptr || IsValidSid(tokenUser->User.Sid) == FALSE)
  {
    setError(errorMessage, QStringLiteral("The current-user scan-spool identity is invalid."));
    return false;
  }

  std::array<BYTE, SECURITY_MAX_SID_SIZE> systemSidStorage{};
  std::array<BYTE, SECURITY_MAX_SID_SIZE> administratorSidStorage{};
  DWORD systemSidBytes = static_cast<DWORD>(systemSidStorage.size());
  DWORD administratorSidBytes = static_cast<DWORD>(administratorSidStorage.size());
  if (
    CreateWellKnownSid(WinLocalSystemSid, nullptr, systemSidStorage.data(), &systemSidBytes)
      == FALSE
    || CreateWellKnownSid(
         WinBuiltinAdministratorsSid,
         nullptr,
         administratorSidStorage.data(),
         &administratorSidBytes)
         == FALSE)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot create trusted scan-spool identities: %1").arg(GetLastError()));
    return false;
  }

  const std::array<PSID, 3> allowedSids{
    tokenUser->User.Sid,
    static_cast<PSID>(systemSidStorage.data()),
    static_cast<PSID>(administratorSidStorage.data()),
  };
  DWORD aclBytes = sizeof(ACL);
  for (const PSID sid : allowedSids)
  {
    const DWORD sidBytes = GetLengthSid(sid);
    constexpr DWORD kAceHeaderBytes = sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD);
    if (
      sidBytes == 0 || aclBytes > std::numeric_limits<DWORD>::max() - kAceHeaderBytes - sidBytes)
    {
      setError(errorMessage, QStringLiteral("The private scan-spool ACL is too large."));
      return false;
    }
    aclBytes += kAceHeaderBytes + sidBytes;
  }
  QByteArray aclStorage(static_cast<qsizetype>(aclBytes), Qt::Uninitialized);
  auto* acl = reinterpret_cast<PACL>(aclStorage.data());
  if (InitializeAcl(acl, aclBytes, ACL_REVISION) == FALSE)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot initialize the private scan-spool ACL: %1").arg(GetLastError()));
    return false;
  }
  for (const PSID sid : allowedSids)
  {
    if (AddAccessAllowedAceEx(acl, ACL_REVISION, 0, FILE_ALL_ACCESS, sid) == FALSE)
    {
      setError(
        errorMessage,
        QStringLiteral("Cannot restrict private scan-spool access: %1").arg(GetLastError()));
      return false;
    }
  }

  SECURITY_DESCRIPTOR descriptor{};
  if (
    InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) == FALSE
    || SetSecurityDescriptorOwner(&descriptor, tokenUser->User.Sid, FALSE) == FALSE
    || SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) == FALSE
    || SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED) == FALSE)
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot build the protected private scan-spool descriptor: %1")
        .arg(GetLastError()));
    return false;
  }
  static_cast<void>(CloseHandle(token));
  token = nullptr;
  constexpr DWORD kSupportedFlags =
    FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_SEQUENTIAL_SCAN;
  if ((fileFlags & ~kSupportedFlags) != 0U)
  {
    setError(errorMessage, QStringLiteral("Unsupported private scan-spool creation flags."));
    return false;
  }
  ULONG createOptions = 0U;
  if ((fileFlags & FILE_FLAG_DELETE_ON_CLOSE) != 0U)
  {
    createOptions |= FILE_DELETE_ON_CLOSE;
  }
  if ((fileFlags & FILE_FLAG_RANDOM_ACCESS) != 0U)
  {
    createOptions |= FILE_RANDOM_ACCESS;
  }
  if ((fileFlags & FILE_FLAG_SEQUENTIAL_SCAN) != 0U)
  {
    createOptions |= FILE_SEQUENTIAL_ONLY;
  }

  DWORD lastError = ERROR_FILE_EXISTS;
  for (int attempt = 0; attempt < 16; ++attempt)
  {
    const QString candidateName = QStringLiteral("%1-p%2-%3.%4")
                                    .arg(prefix)
                                    .arg(QCoreApplication::applicationPid())
                                    .arg(QUuid::createUuid().toString(QUuid::Id128))
                                    .arg(suffix);
    const RelativeScanSpoolOpenResult opened = openRelativeScanSpool(
      m_directory,
      candidateName,
      desiredAccess,
      shareMode,
      FILE_CREATE,
      FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED,
      createOptions,
      &descriptor);
    if (opened.handle == INVALID_HANDLE_VALUE)
    {
      lastError = opened.error;
      if (lastError == ERROR_FILE_EXISTS || lastError == ERROR_ALREADY_EXISTS)
      {
        continue;
      }
      break;
    }

    FILE_ATTRIBUTE_TAG_INFO attributes{};
    FILE_ID_INFO identity{};
    const QString candidatePath = QDir(m_directory.path()).filePath(candidateName);
    const QString lexicalChildPath = absoluteWindowsPath(candidatePath);
    const QString finalChildPath = finalWindowsPathForHandle(opened.handle);
    const bool verified =
      GetFileInformationByHandleEx(
        opened.handle, FileAttributeTagInfo, &attributes, sizeof(attributes))
        != FALSE
      && (attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
           == 0U
      && GetFileInformationByHandleEx(opened.handle, FileIdInfo, &identity, sizeof(identity))
           != FALSE
      && identity.VolumeSerialNumber == m_directory.volumeSerial() && !lexicalChildPath.isEmpty()
      && !finalChildPath.isEmpty()
      && normalizedWindowsPathForComparison(lexicalChildPath)
           == normalizedWindowsPathForComparison(finalChildPath);
    if (!verified)
    {
      lastError = ERROR_INVALID_DATA;
      FILE_DISPOSITION_INFO disposition{};
      disposition.DeleteFile = TRUE;
      static_cast<void>(SetFileInformationByHandle(
        opened.handle, FileDispositionInfo, &disposition, sizeof(disposition)));
      static_cast<void>(CloseHandle(opened.handle));
      if ((fileFlags & FILE_FLAG_DELETE_ON_CLOSE) == 0U)
      {
        const RelativeScanSpoolOpenResult cleanup = openRelativeScanSpool(
          m_directory, candidateName, DELETE | FILE_READ_ATTRIBUTES, 0U, FILE_OPEN, 0U, 0U);
        if (cleanup.handle != INVALID_HANDLE_VALUE && regularNonReparseFile(cleanup.handle))
        {
          static_cast<void>(SetFileInformationByHandle(
            cleanup.handle, FileDispositionInfo, &disposition, sizeof(disposition)));
        }
        if (cleanup.handle != INVALID_HANDLE_VALUE)
        {
          static_cast<void>(CloseHandle(cleanup.handle));
        }
      }
      break;
    }

    m_handle = opened.handle;
    m_leafName = candidateName;
    m_path = candidatePath;
    m_identity = identity;
    m_identityValid = true;
    return true;
  }

  setError(errorMessage, QStringLiteral("Cannot create a private scan spool: %1").arg(lastError));
  return false;
}

ReleasedPrivateScanSpoolHandle PrivateScanSpoolHandle::release() noexcept
{
  const HANDLE handle = m_handle;
  m_handle = INVALID_HANDLE_VALUE;
  dedup::OperationHandleBudget::Lease fileReservation = m_namespaceHandleReservation.splitOff(1);
  m_path.clear();
  m_leafName.clear();
  m_identity = {};
  m_identityValid = false;
  m_directory.reset();
  m_namespaceHandleReservation.release();
  return {handle, std::move(fileReservation)};
}

QString PrivateScanSpoolHandle::fileName() const
{
  return m_path;
}

void PrivateScanSpoolHandle::reset() noexcept
{
  if (m_handle == INVALID_HANDLE_VALUE)
  {
    m_path.clear();
    m_leafName.clear();
    m_identity = {};
    m_identityValid = false;
    m_directory.reset();
    m_namespaceHandleReservation.release();
    return;
  }

  const HANDLE originalHandle = m_handle;
  m_handle = INVALID_HANDLE_VALUE;
  static_cast<void>(CloseHandle(originalHandle));

  if (!m_leafName.isEmpty() && m_identityValid)
  {
    const RelativeScanSpoolOpenResult reopened = openRelativeScanSpool(
      m_directory, m_leafName, DELETE | FILE_READ_ATTRIBUTES, 0U, FILE_OPEN, 0U, 0U);
    if (reopened.handle != INVALID_HANDLE_VALUE)
    {
      FILE_ATTRIBUTE_TAG_INFO attributes{};
      FILE_ID_INFO identity{};
      const bool sameRegularFile =
        GetFileInformationByHandleEx(
          reopened.handle, FileAttributeTagInfo, &attributes, sizeof(attributes))
          != FALSE
        && (attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
             == 0U
        && GetFileInformationByHandleEx(reopened.handle, FileIdInfo, &identity, sizeof(identity))
             != FALSE
        && identity.VolumeSerialNumber == m_identity.VolumeSerialNumber
        && std::memcmp(&identity.FileId, &m_identity.FileId, sizeof(identity.FileId)) == 0;
      if (sameRegularFile)
      {
        FILE_DISPOSITION_INFO disposition{};
        disposition.DeleteFile = TRUE;
        static_cast<void>(SetFileInformationByHandle(
          reopened.handle, FileDispositionInfo, &disposition, sizeof(disposition)));
      }
      static_cast<void>(CloseHandle(reopened.handle));
    }
  }
  m_path.clear();
  m_leafName.clear();
  m_identity = {};
  m_identityValid = false;
  m_directory.reset();
  m_namespaceHandleReservation.release();
}

void PrivateScanSpoolHandle::setError(QString* target, QString message)
{
  if (target != nullptr)
  {
    *target = std::move(message);
  }
}
#endif

void scavengeStaleScanSpools(
  const std::function<bool()>& cancellationRequested,
  const std::function<void()>& beforeEntryForTesting)
{
  if (cancellationRequested && cancellationRequested())
  {
    return;
  }
  static const QRegularExpression ownedName(QStringLiteral(
    R"(^fsdc-scan-(eligibility|identities|schedule|fifo)-p([1-9][0-9]*)-(?:[A-Za-z0-9]{6}|[0-9a-f]{32})\.(tmp|sqlite(?:-(?:journal|wal|shm))?)$)"));
  const auto matchesOwnedSpoolNameFilter = [](const QString& fileName) {
    const bool temporarySpool = (fileName.startsWith(QStringLiteral("fsdc-scan-eligibility-"))
                                 || fileName.startsWith(QStringLiteral("fsdc-scan-fifo-")))
                                && fileName.endsWith(QStringLiteral(".tmp"));
    const bool sqliteSpool =
      (fileName.startsWith(QStringLiteral("fsdc-scan-identities-"))
       || fileName.startsWith(QStringLiteral("fsdc-scan-schedule-")))
      && (fileName.endsWith(QStringLiteral(".sqlite"))
          || fileName.endsWith(QStringLiteral(".sqlite-journal"))
          || fileName.endsWith(QStringLiteral(".sqlite-wal"))
          || fileName.endsWith(QStringLiteral(".sqlite-shm")));
    return temporarySpool || sqliteSpool;
  };
#ifdef Q_OS_WIN
  ValidatedScanSpoolDirectory directory;
  if (!directory.open())
  {
    return;
  }
#else
  QDirIterator files(
    QDir::tempPath(),
    QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
    QDirIterator::NoIteratorFlags);
#endif
  // Stream the directory with O(1) state. Invalid names, live/locked files,
  // reparse points, and failed deletions do not consume the deletion budget,
  // so a stable hostile prefix cannot hide a later stale spool forever.
  constexpr int kMaximumDeletedEntries = 4096;
  int deletedEntries = 0;
#ifdef Q_OS_WIN
  constexpr std::size_t kDirectoryBufferBytes = std::size_t{64U} * 1024U;
  static_assert(kDirectoryBufferBytes % sizeof(std::uint64_t) == 0U);
  static_assert(alignof(std::uint64_t) >= alignof(FILE_ID_EXTD_DIR_INFO));
  std::vector<std::uint64_t> directoryWords(kDirectoryBufferBytes / sizeof(std::uint64_t));
  auto* const directoryBuffer = reinterpret_cast<std::byte*>(directoryWords.data());
  bool firstFetch = true;
  while (deletedEntries < kMaximumDeletedEntries)
  {
    if (cancellationRequested && cancellationRequested())
    {
      return;
    }
    const FILE_INFO_BY_HANDLE_CLASS informationClass =
      firstFetch ? FileIdExtdDirectoryRestartInfo : FileIdExtdDirectoryInfo;
    if (
      GetFileInformationByHandleEx(
        directory.handle(),
        informationClass,
        directoryBuffer,
        static_cast<DWORD>(kDirectoryBufferBytes))
      == FALSE)
    {
      if (GetLastError() == ERROR_NO_MORE_FILES)
      {
        return;
      }
      return;
    }
    firstFetch = false;

    std::size_t offset = 0U;
    while (deletedEntries < kMaximumDeletedEntries)
    {
      constexpr std::size_t kRecordHeader = offsetof(FILE_ID_EXTD_DIR_INFO, FileName);
      if (offset + kRecordHeader > kDirectoryBufferBytes)
      {
        return;
      }
      const auto recordAddress = reinterpret_cast<std::uintptr_t>(directoryBuffer + offset);
      if (recordAddress % alignof(FILE_ID_EXTD_DIR_INFO) != 0U)
      {
        return;
      }
      const auto* record = reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*>(directoryBuffer + offset);
      const std::size_t nameBytes = record->FileNameLength;
      if (
        nameBytes % sizeof(wchar_t) != 0U
        || nameBytes > kDirectoryBufferBytes - offset - kRecordHeader)
      {
        return;
      }
      const DWORD nextOffset = record->NextEntryOffset;
      if (
        nextOffset != 0U
        && (nextOffset < kRecordHeader || nextOffset % alignof(FILE_ID_EXTD_DIR_INFO) != 0U || nextOffset > kDirectoryBufferBytes - offset))
      {
        return;
      }

      const QString fileName = QString::fromWCharArray(
        record->FileName, static_cast<qsizetype>(nameBytes / sizeof(wchar_t)));
      if (fileName != QStringLiteral(".") && fileName != QStringLiteral(".."))
      {
        if (cancellationRequested && cancellationRequested())
        {
          return;
        }
        if (beforeEntryForTesting)
        {
          beforeEntryForTesting();
        }
        if (cancellationRequested && cancellationRequested())
        {
          return;
        }
        if (matchesOwnedSpoolNameFilter(fileName))
        {
          const QRegularExpressionMatch ownedMatch = ownedName.match(fileName);
          if (ownedMatch.hasMatch())
          {
            bool validProcessId = false;
            static_cast<void>(ownedMatch.captured(2).toULongLong(&validProcessId));
            if (
              validProcessId
              && removeStaleSpoolSetMemberWithExclusiveOwnership(
                directory, fileName, &record->FileId))
            {
              ++deletedEntries;
            }
          }
        }
      }
      if (nextOffset == 0U)
      {
        break;
      }
      offset += nextOffset;
    }
  }
#else
  while (deletedEntries < kMaximumDeletedEntries)
  {
    if (cancellationRequested && cancellationRequested())
    {
      return;
    }
    // Do not give QDirIterator name filters the whole directory at once: on a
    // large TEMP directory, hasNext() would internally skip every unrelated
    // entry without giving cancellation a dispatch point. Streaming all
    // entries keeps cancellation bounded while the prefix check below retains
    // the same owned-name allowlist.
    if (!files.hasNext())
    {
      break;
    }
    if (cancellationRequested && cancellationRequested())
    {
      return;
    }
    const QString path = files.next();
    if (beforeEntryForTesting)
    {
      beforeEntryForTesting();
    }
    if (cancellationRequested && cancellationRequested())
    {
      return;
    }
    const QString fileName = QFileInfo(path).fileName();
    if (!matchesOwnedSpoolNameFilter(fileName))
    {
      continue;
    }
    const QFileInfo info = files.fileInfo();
    if (info.isSymLink() || !info.isFile())
    {
      continue;
    }

    const QRegularExpressionMatch ownedMatch = ownedName.match(fileName);
    if (ownedMatch.hasMatch())
    {
      bool validProcessId = false;
      const quint64 processId = ownedMatch.captured(2).toULongLong(&validProcessId);
      if (!validProcessId)
      {
        continue;
      }
      if (!processOwnerIsAlive(processId))
      {
        if (removeStaleSpoolWithExclusiveOwnership(path))
        {
          ++deletedEntries;
        }
      }
    }
  }
#endif
}

EligibilitySpool::~EligibilitySpool()
{
  m_file.close();
#ifndef Q_OS_WIN
  if (!m_filePath.isEmpty())
  {
    static_cast<void>(QFile::remove(m_filePath));
  }
#endif
}

bool EligibilitySpool::open(
  const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
  const std::atomic_bool* cancellationToken,
  QString* errorMessage,
  const std::function<void()>& afterNamespaceLeaseForTesting,
  const std::function<void(qsizetype)>& observeNamespaceHandlesForTesting)
{
#ifdef Q_OS_WIN
  PrivateScanSpoolHandle privateFile;
  if (!privateFile.create(
        QLatin1StringView(kEligibilitySpoolPrefix),
        QLatin1StringView("tmp"),
        GENERIC_READ | GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_SEQUENTIAL_SCAN,
        0,
        handleBudget,
        cancellationToken,
        errorMessage,
        afterNamespaceLeaseForTesting,
        observeNamespaceHandlesForTesting))
  {
    return false;
  }
  m_filePath = privateFile.fileName();
  ReleasedPrivateScanSpoolHandle released = privateFile.release();
  const HANDLE nativeHandle = released.handle;
  const int descriptor =
    _open_osfhandle(reinterpret_cast<intptr_t>(nativeHandle), _O_BINARY | _O_NOINHERIT | _O_RDWR);
  if (descriptor < 0)
  {
    static_cast<void>(CloseHandle(nativeHandle));
    setError(
      errorMessage,
      QStringLiteral("Cannot bind the crash-delete-safe eligibility spool handle."));
    return false;
  }
  if (!m_file.open(descriptor, QIODevice::ReadWrite, QFileDevice::AutoCloseHandle))
  {
    static_cast<void>(_close(descriptor));
    setError(
      errorMessage,
      QStringLiteral("Cannot open scan eligibility spool: %1").arg(m_file.errorString()));
    return false;
  }
  m_fileHandleReservation = std::move(released.reservation);
#else
  static_cast<void>(handleBudget);
  static_cast<void>(cancellationToken);
  static_cast<void>(afterNamespaceLeaseForTesting);
  static_cast<void>(observeNamespaceHandlesForTesting);
  QTemporaryFile placeholder(
    ownedSpoolTemplate(QLatin1StringView(kEligibilitySpoolPrefix), QLatin1StringView("tmp")));
  placeholder.setAutoRemove(false);
  if (!placeholder.open())
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot create scan eligibility spool: %1").arg(placeholder.errorString()));
    return false;
  }
  m_filePath = placeholder.fileName();
  placeholder.close();
  m_file.setFileName(m_filePath);
  if (!m_file.open(QIODevice::ReadWrite))
  {
    static_cast<void>(QFile::remove(m_filePath));
    setError(
      errorMessage,
      QStringLiteral("Cannot open scan eligibility spool: %1").arg(m_file.errorString()));
    return false;
  }
  if (!QFile::remove(m_filePath))
  {
    m_file.close();
    static_cast<void>(QFile::remove(m_filePath));
    setError(errorMessage, QStringLiteral("Cannot unlink the live scan eligibility spool."));
    return false;
  }
#endif
  return true;
}

bool EligibilitySpool::append(
  const DiscoveredCandidate& candidate, QString* errorMessage, qint64* recordOffset)
{
  const QString relativePath = nativePathToQString(candidate.relativePath);
  if (candidate.sourceScopeIndex < 0 || relativePath.isEmpty())
  {
    setError(
      errorMessage, QStringLiteral("Cannot serialize an unbound scan eligibility record."));
    return false;
  }

  const QString previousPath = m_independentlyReadableRecords
                                 ? QString()
                                 : m_writtenPreviousPaths.value(candidate.sourceScopeIndex);
  const qsizetype maximumPrefix = qMin(previousPath.size(), relativePath.size());
  qsizetype commonPrefix = 0;
  while (commonPrefix < maximumPrefix
         && previousPath.at(commonPrefix) == relativePath.at(commonPrefix))
  {
    ++commonPrefix;
  }
  if (commonPrefix > static_cast<qsizetype>(std::numeric_limits<quint32>::max()))
  {
    setError(errorMessage, QStringLiteral("Scan eligibility locator prefix exceeds its limit."));
    return false;
  }

  constexpr quint8 kSkipReasonMask = 0x07U;
  constexpr quint8 kIdentityValidFlag = 0x08U;
  constexpr quint8 kParentIdentityValidFlag = 0x10U;
  constexpr quint8 kCheckedGenerationKnownFlag = 0x20U;
  constexpr quint8 kMembershipPresentFlag = 0x40U;
  constexpr quint8 kCloudBackedFlag = 0x80U;
  const quint8 flags = (static_cast<quint8>(candidate.skipReason) & kSkipReasonMask)
                       | (candidate.identityValid ? kIdentityValidFlag : 0U)
                       | (candidate.parentIdentityValid ? kParentIdentityValidFlag : 0U)
                       | (candidate.checkedGenerationAtLeaseKnown ? kCheckedGenerationKnownFlag : 0U)
                       | (candidate.membershipPresentAtLease ? kMembershipPresentFlag : 0U)
                       | (candidate.cloudBacked ? kCloudBackedFlag : 0U);
  QByteArray payload;
  QDataStream record(&payload, QIODevice::WriteOnly);
  configure(record);
  // Per-scope prefix compression preserves the exact UTF-16 locator while
  // avoiding millions of repeated directory prefixes. Only the enumerated
  // physical keys cross the traversal/content-open barrier; the complete
  // snapshots are reacquired from the deferred authorized handles.
  record << kRecordVersion << static_cast<qint32>(candidate.sourceScopeIndex)
         << candidate.durableJobId << candidate.cacheValidationRequeuePathKey
         << static_cast<quint32>(commonPrefix) << relativePath.sliced(commonPrefix)
         << static_cast<quint8>(candidate.mediaType) << candidate.sizeBytes << candidate.createdMs
         << candidate.modifiedMs << candidate.accessedMs << flags
         << static_cast<qint32>(candidate.checkedGenerationAtLease);
  if (candidate.identityValid)
  {
    writeIdentityKey(record, candidate.identity);
  }
  if (candidate.parentIdentityValid)
  {
    writeIdentityKey(record, candidate.parentIdentity);
  }
  if (record.status() != QDataStream::Ok || payload.isEmpty())
  {
    setError(errorMessage, QStringLiteral("Cannot serialize scan eligibility record."));
    return false;
  }
  if (payload.size() > kMaxRecordBytes)
  {
    setError(errorMessage, QStringLiteral("Scan eligibility record exceeds its size limit."));
    return false;
  }
  const qint64 framedBytes = static_cast<qint64>(sizeof(quint32)) + payload.size();
  if (framedBytes > m_maximumSegmentBytes)
  {
    setError(
      errorMessage, QStringLiteral("Scan eligibility record exceeds its bounded segment size."));
    return false;
  }

  const bool needsSegmentBoundary =
    m_segmentBytesWritten > 0 && framedBytes > m_maximumSegmentBytes - m_segmentBytesWritten;
  const qint64 boundaryBytes = needsSegmentBoundary ? static_cast<qint64>(sizeof(quint32)) : 0;
  if (
    m_bytesWritten > m_maximumTotalBytes || boundaryBytes > m_maximumTotalBytes - m_bytesWritten
    || framedBytes > m_maximumTotalBytes - m_bytesWritten - boundaryBytes)
  {
    setError(
      errorMessage,
      QStringLiteral("Scan eligibility spool reached its bounded %1 MiB total safety limit.")
        .arg(m_maximumTotalBytes / (1024LL * 1024LL)));
    return false;
  }

  QDataStream output(&m_file);
  configure(output);
  m_writeDirty = true;
  if (needsSegmentBoundary)
  {
    // Zero is an unambiguous segment boundary because candidate frames are
    // always non-empty. Segments cap individual framing/accounting units,
    // while the single delete-on-close file avoids an unbounded handle set.
    output << quint32{0};
    if (output.status() != QDataStream::Ok)
    {
      setError(
        errorMessage,
        QStringLiteral("Cannot delimit scan eligibility spool segment: %1")
          .arg(m_file.errorString()));
      return false;
    }
    m_bytesWritten += static_cast<qint64>(sizeof(quint32));
    m_segmentBytesWritten = 0;
    ++m_segmentCount;
  }
  if (m_segmentCount == 0)
  {
    m_segmentCount = 1;
  }
  const qint64 currentRecordOffset = m_file.pos();
  if (currentRecordOffset < 0)
  {
    setError(errorMessage, QStringLiteral("Cannot locate scan eligibility spool record."));
    return false;
  }
  output << static_cast<quint32>(payload.size());
  if (output.status() != QDataStream::Ok || m_file.write(payload) != payload.size())
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot write scan eligibility spool: %1").arg(m_file.errorString()));
    return false;
  }
  m_bytesWritten += framedBytes;
  m_segmentBytesWritten += framedBytes;
  ++m_recordCount;
  m_writtenPreviousPaths.insert(candidate.sourceScopeIndex, relativePath);
  if (recordOffset != nullptr)
  {
    *recordOffset = currentRecordOffset;
  }
  if (m_bytesWritten > m_maximumTotalBytes || m_file.pos() > m_maximumTotalBytes)
  {
    setError(errorMessage, QStringLiteral("Scan eligibility spool exceeded its total bound."));
    return false;
  }
  return true;
}

bool EligibilitySpool::rewind(QString* errorMessage)
{
  if (!flushPendingWrites(errorMessage) || !m_file.seek(0))
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot rewind scan eligibility spool: %1").arg(m_file.errorString()));
    return false;
  }
  m_readPreviousPaths.clear();
  return true;
}

EligibilitySpoolReadResult
  EligibilitySpool::readNext(DiscoveredCandidate* candidate, QString* errorMessage, qint64* recordOffset)
{
  if (!flushPendingWrites(errorMessage))
  {
    return EligibilitySpoolReadResult::Error;
  }
  if (candidate == nullptr)
  {
    setError(errorMessage, QStringLiteral("Scan eligibility output is missing."));
    return EligibilitySpoolReadResult::Error;
  }
  QDataStream input(&m_file);
  configure(input);
  quint32 payloadBytes = 0;
  qint64 decodedRecordOffset = -1;
  do
  {
    if (m_file.atEnd())
    {
      return EligibilitySpoolReadResult::End;
    }
    decodedRecordOffset = m_file.pos();
    input >> payloadBytes;
    if (input.status() != QDataStream::Ok)
    {
      setError(
        errorMessage, QStringLiteral("Scan eligibility spool has an invalid record frame."));
      return EligibilitySpoolReadResult::Error;
    }
  } while (payloadBytes == 0U);
  if (recordOffset != nullptr)
  {
    *recordOffset = decodedRecordOffset;
  }
  if (
    payloadBytes > static_cast<quint32>(kMaxRecordBytes)
    || static_cast<qint64>(payloadBytes) > m_file.bytesAvailable())
  {
    setError(errorMessage, QStringLiteral("Scan eligibility spool has an invalid record frame."));
    return EligibilitySpoolReadResult::Error;
  }
  const QByteArray payload = m_file.read(static_cast<qint64>(payloadBytes));
  if (payload.size() != static_cast<qsizetype>(payloadBytes))
  {
    setError(errorMessage, QStringLiteral("Scan eligibility spool ended inside a record."));
    return EligibilitySpoolReadResult::Error;
  }

  QDataStream record(payload);
  configure(record);
  DiscoveredCandidate decoded;
  quint16 version = 0;
  qint32 sourceScopeIndex = -1;
  quint32 commonPrefix = 0;
  QString pathSuffix;
  quint8 mediaType = 0;
  quint8 flags = 0;
  qint32 checkedGenerationAtLease = 0;
  record >> version >> sourceScopeIndex >> decoded.durableJobId
    >> decoded.cacheValidationRequeuePathKey >> commonPrefix >> pathSuffix
    >> mediaType
    >> decoded.sizeBytes >> decoded.createdMs >> decoded.modifiedMs >> decoded.accessedMs
    >> flags >> checkedGenerationAtLease;
  constexpr quint8 kSkipReasonMask = 0x07U;
  constexpr quint8 kIdentityValidFlag = 0x08U;
  constexpr quint8 kParentIdentityValidFlag = 0x10U;
  constexpr quint8 kCheckedGenerationKnownFlag = 0x20U;
  constexpr quint8 kMembershipPresentFlag = 0x40U;
  constexpr quint8 kCloudBackedFlag = 0x80U;
  constexpr quint8 kKnownFlags = kSkipReasonMask | kIdentityValidFlag | kParentIdentityValidFlag
    | kCheckedGenerationKnownFlag | kMembershipPresentFlag | kCloudBackedFlag;
  const quint8 skipReason = flags & kSkipReasonMask;
  const bool identityValid = (flags & kIdentityValidFlag) != 0U;
  const bool parentIdentityValid = (flags & kParentIdentityValidFlag) != 0U;
  const QString previousPath = m_readPreviousPaths.value(sourceScopeIndex);
  const bool identitiesDecoded =
    (!identityValid || readIdentityKey(record, &decoded.identity))
    && (!parentIdentityValid || readIdentityKey(record, &decoded.parentIdentity));
  if (
    record.status() != QDataStream::Ok || !record.atEnd() || version != kRecordVersion
    || sourceScopeIndex < 0 || decoded.durableJobId < 0 || checkedGenerationAtLease < 0
    || commonPrefix > static_cast<quint32>(previousPath.size())
    || (m_independentlyReadableRecords && commonPrefix != 0U)
    || mediaType < static_cast<quint8>(dedup::MediaType::Photo)
    || mediaType > static_cast<quint8>(dedup::MediaType::Video)
    || skipReason > static_cast<quint8>(CandidateSkipReason::ProbeFailed)
    || (flags & static_cast<quint8>(~kKnownFlags)) != 0U || !identitiesDecoded)
  {
    setError(errorMessage, QStringLiteral("Scan eligibility spool contains invalid data."));
    return EligibilitySpoolReadResult::Error;
  }
  const QString relativePath =
    previousPath.left(static_cast<qsizetype>(commonPrefix)) + pathSuffix;
  if (relativePath.isEmpty())
  {
    setError(errorMessage, QStringLiteral("Scan eligibility spool contains an empty locator."));
    return EligibilitySpoolReadResult::Error;
  }
  decoded.relativePath = dedup::nativePath(relativePath);
  decoded.mediaType = static_cast<dedup::MediaType>(mediaType);
  decoded.sourceScopeIndex = sourceScopeIndex;
  decoded.skipReason = static_cast<CandidateSkipReason>(skipReason);
  decoded.identityValid = identityValid;
  decoded.parentIdentityValid = parentIdentityValid;
  decoded.checkedGenerationAtLease = checkedGenerationAtLease;
  decoded.checkedGenerationAtLeaseKnown = (flags & kCheckedGenerationKnownFlag) != 0U;
  decoded.membershipPresentAtLease = (flags & kMembershipPresentFlag) != 0U;
  decoded.cloudBacked = (flags & kCloudBackedFlag) != 0U;
  decoded.oldestMs =
    dedup::minPositive3(decoded.createdMs, decoded.modifiedMs, decoded.accessedMs);
  decoded.newestMs = dedup::max3(decoded.createdMs, decoded.modifiedMs, decoded.accessedMs);
  m_readPreviousPaths.insert(sourceScopeIndex, relativePath);
  *candidate = std::move(decoded);
  return EligibilitySpoolReadResult::Candidate;
}

EligibilitySpoolReadResult
  EligibilitySpool::readAtOffset(const qint64 recordOffset, DiscoveredCandidate* candidate, QString* errorMessage)
{
  if (recordOffset < 0 || recordOffset >= m_bytesWritten)
  {
    setError(errorMessage, QStringLiteral("Scan schedule contains an invalid spool offset."));
    return EligibilitySpoolReadResult::Error;
  }
  if (!flushPendingWrites(errorMessage) || !m_file.seek(recordOffset))
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot seek scan eligibility spool: %1").arg(m_file.errorString()));
    return EligibilitySpoolReadResult::Error;
  }
  return readNext(candidate, errorMessage);
}

qint64 EligibilitySpool::recordCount() const noexcept
{
  return m_recordCount;
}

qint64 EligibilitySpool::bytesWritten() const noexcept
{
  return m_bytesWritten;
}

qint64 EligibilitySpool::segmentCount() const noexcept
{
  return m_segmentCount;
}

QString EligibilitySpool::fileName() const
{
  return m_filePath;
}

bool EligibilitySpool::flushPendingWrites(QString* errorMessage)
{
  if (!m_writeDirty)
  {
    return true;
  }
  if (!m_file.flush())
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot flush scan eligibility spool: %1").arg(m_file.errorString()));
    return false;
  }
  m_writeDirty = false;
  if (m_observeFlushForTesting)
  {
    m_observeFlushForTesting();
  }
  return true;
}

void EligibilitySpool::configure(QDataStream& stream)
{
  stream.setVersion(QDataStream::Qt_6_0);
  stream.setByteOrder(QDataStream::LittleEndian);
}

void EligibilitySpool::writeIdentityKey(QDataStream& stream, const dedup::PhysicalFileIdentity& identity)
{
  const QByteArray fileId = dedup::fileIdBytes(identity.fileId);
  stream << static_cast<quint64>(identity.volumeSerial);
  if (
    fileId.size() != static_cast<qsizetype>(dedup::FileId128{}.size())
    || stream.writeRawData(fileId.constData(), static_cast<qsizetype>(fileId.size()))
         != fileId.size())
  {
    stream.setStatus(QDataStream::WriteFailed);
  }
}

bool EligibilitySpool::readIdentityKey(QDataStream& stream, dedup::PhysicalFileIdentity* identity)
{
  if (identity == nullptr)
  {
    return false;
  }
  quint64 volumeSerial = 0;
  QByteArray fileId(static_cast<qsizetype>(dedup::FileId128{}.size()), Qt::Uninitialized);
  stream >> volumeSerial;
  if (
    stream.status() != QDataStream::Ok
    || stream.readRawData(fileId.data(), fileId.size()) != fileId.size()
    || !dedup::fileIdFromBytes(fileId, &identity->fileId))
  {
    return false;
  }
  identity->volumeSerial = volumeSerial;
  return true;
}

void EligibilitySpool::setError(QString* target, QString message)
{
  if (target != nullptr)
  {
    *target = std::move(message);
  }
}

CleanupScheduleIndex::CleanupScheduleIndex(
  std::function<void()> afterNamespaceLeaseForTesting,
  std::function<void()> beforeDatabaseOpenForTesting)
  : m_afterNamespaceLeaseForTesting(std::move(afterNamespaceLeaseForTesting))
  , m_beforeDatabaseOpenForTesting(std::move(beforeDatabaseOpenForTesting))
#ifndef Q_OS_WIN
  , m_file(
      ownedSpoolTemplate(QLatin1StringView(kCleanupSchedulePrefix), QLatin1StringView("sqlite")))
#endif
{
#ifndef Q_OS_WIN
  m_file.setAutoRemove(false);
#endif
}

CleanupScheduleIndex::~CleanupScheduleIndex()
{
  m_insertRankable = QSqlQuery();
  m_insertDeferred = QSqlQuery();
  m_takePriority = QSqlQuery();
  m_takeAgingSpoolBatch = QSqlQuery();
  m_takeDeferred = QSqlQuery();
  m_removePriority = QSqlQuery();
  if (m_database.isValid())
  {
    if (m_database.isOpen())
    {
      m_database.rollback();
      m_database.close();
    }
    m_database = QSqlDatabase();
  }
  if (!m_connectionName.isEmpty())
  {
    QSqlDatabase::removeDatabase(m_connectionName);
  }
#ifdef Q_OS_WIN
  m_fileGuard.reset();
#else
  if (!m_databasePath.isEmpty())
  {
    static_cast<void>(QFile::remove(m_databasePath));
    static_cast<void>(QFile::remove(m_databasePath + QStringLiteral("-journal")));
    static_cast<void>(QFile::remove(m_databasePath + QStringLiteral("-wal")));
    static_cast<void>(QFile::remove(m_databasePath + QStringLiteral("-shm")));
  }
#endif
}

bool CleanupScheduleIndex::open(
  const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
  const std::atomic_bool* cancellationToken,
  QString* errorMessage,
  const std::function<void(qsizetype)>& observeNamespaceHandlesForTesting)
{
  m_capacityLimitExceeded = false;
  m_effectiveMaxPageCount = -1;
#ifdef Q_OS_WIN
  if (!m_fileGuard.create(
        QLatin1StringView(kCleanupSchedulePrefix),
        QLatin1StringView("sqlite"),
        GENERIC_READ | GENERIC_WRITE | FILE_READ_ATTRIBUTES | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_FLAG_RANDOM_ACCESS,
        1,
        handleBudget,
        cancellationToken,
        errorMessage,
        m_afterNamespaceLeaseForTesting,
        observeNamespaceHandlesForTesting))
  {
    return false;
  }
  m_databasePath = m_fileGuard.fileName();
#else
  static_cast<void>(handleBudget);
  static_cast<void>(cancellationToken);
  static_cast<void>(observeNamespaceHandlesForTesting);
  if (!m_file.open())
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot create Cleanup schedule index: %1").arg(m_file.errorString()));
    return false;
  }
  m_databasePath = m_file.fileName();
  if (!m_file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner))
  {
    setError(errorMessage, QStringLiteral("Cannot restrict Cleanup schedule index access."));
    return false;
  }
#endif

  m_connectionName =
    QStringLiteral("scan_cleanup_schedule_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  m_database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
  m_database.setDatabaseName(m_databasePath);
  if (m_beforeDatabaseOpenForTesting)
  {
    m_beforeDatabaseOpenForTesting();
  }
  if (!m_database.open())
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot open Cleanup schedule index: %1")
        .arg(m_database.lastError().text()));
    return false;
  }
#ifndef Q_OS_WIN
  m_file.close();
#endif

  const QStringList setupStatements{
    QStringLiteral("PRAGMA page_size = 4096"),
    QStringLiteral("PRAGMA journal_mode = OFF"),
    QStringLiteral("PRAGMA synchronous = OFF"),
    QStringLiteral("PRAGMA temp_store = FILE"),
    QStringLiteral("PRAGMA mmap_size = 0"),
    QStringLiteral("PRAGMA cache_size = -4096"),
    QStringLiteral("PRAGMA max_page_count = %1").arg(m_maxPageCount),
  };
  for (const QString& statement : setupStatements)
  {
    QSqlQuery setup(m_database);
    if (!setup.exec(statement))
    {
      setError(
        errorMessage,
        QStringLiteral("Cannot configure Cleanup schedule index: %1")
          .arg(setup.lastError().text()));
      return false;
    }
  }
  {
    QSqlQuery maxPageQuery(m_database);
    if (!maxPageQuery.exec(QStringLiteral("PRAGMA max_page_count")) || !maxPageQuery.next())
    {
      setError(
        errorMessage,
        QStringLiteral("Cannot verify Cleanup schedule index max_page_count: %1")
          .arg(maxPageQuery.lastError().text()));
      return false;
    }
    m_effectiveMaxPageCount = maxPageQuery.value(0).toLongLong();
  }

  QString schemaError;
  const auto createExactFiveRelation = [&](const QString& tableName) {
    QSqlQuery create(m_database);
    const bool created =
      create.exec(QStringLiteral(
                    "CREATE TABLE %1 ("
                    "sequence INTEGER NOT NULL PRIMARY KEY CHECK(sequence >= 0), "
                    "spool_offset INTEGER NOT NULL UNIQUE CHECK(spool_offset >= 0), "
                    "device_slot INTEGER NOT NULL CHECK(device_slot >= 0), "
                    "media_type INTEGER NOT NULL CHECK(media_type IN (1, 2)), "
                    "size_bytes INTEGER NOT NULL CHECK(size_bytes >= 0)) STRICT, WITHOUT ROWID")
                    .arg(tableName));
    if (!created)
    {
      schemaError = create.lastError().text();
    }
    return created;
  };
  if (
    !createExactFiveRelation(QStringLiteral("schedule_rankable"))
    || !createExactFiveRelation(QStringLiteral("schedule_deferred"))
    || !createExactFiveRelation(QStringLiteral("schedule_priority")))
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot create exact-five Cleanup schedule relations: %1").arg(schemaError));
    return false;
  }
  QSqlQuery createIndex(m_database);
  const QStringList indexStatements{
    QStringLiteral(
      "CREATE INDEX idx_cleanup_rankable_cohort ON schedule_rankable("
      "media_type, size_bytes, sequence)"),
    QStringLiteral(
      "CREATE INDEX idx_cleanup_priority_age ON schedule_priority(spool_offset, sequence)"),
  };
  for (const QString& statement : indexStatements)
  {
    if (!createIndex.exec(statement))
    {
      setError(
        errorMessage,
        QStringLiteral("Cannot index exact-five Cleanup schedule relations: %1")
          .arg(createIndex.lastError().text()));
      return false;
    }
  }
  if (!m_database.transaction())
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot start Cleanup schedule index: %1")
        .arg(m_database.lastError().text()));
    return false;
  }
  m_insertRankable = QSqlQuery(m_database);
  m_insertDeferred = QSqlQuery(m_database);
  if (
    !m_insertRankable.prepare(QStringLiteral(
      "INSERT INTO schedule_rankable(sequence, spool_offset, device_slot, media_type, "
      "size_bytes) "
      "VALUES(?, ?, ?, ?, ?)"))
    || !m_insertDeferred.prepare(QStringLiteral(
      "INSERT INTO schedule_deferred(sequence, spool_offset, device_slot, media_type, "
      "size_bytes) "
      "VALUES(?, ?, ?, ?, ?)")))
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot prepare Cleanup schedule index: %1")
        .arg(m_database.lastError().text()));
    return false;
  }
  return true;
}

bool CleanupScheduleIndex::appendCompleted(
  const qint64 sequence,
  const qint64 spoolOffset,
  const int deviceSlot,
  const dedup::MediaType mediaType,
  const qint64 sizeBytes,
  const bool canonicalRankable,
  QString* errorMessage)
{
  if (
    m_sealed || sequence != m_completedRowCount || spoolOffset < 0 || deviceSlot < 0
    || sizeBytes < 0
    || (mediaType != dedup::MediaType::Photo && mediaType != dedup::MediaType::Video))
  {
    setError(errorMessage, QStringLiteral("Cleanup schedule candidate is invalid."));
    return false;
  }
  QSqlQuery& insert = canonicalRankable ? m_insertRankable : m_insertDeferred;
  insert.bindValue(0, sequence);
  insert.bindValue(1, spoolOffset);
  insert.bindValue(2, deviceSlot);
  insert.bindValue(3, static_cast<int>(mediaType));
  insert.bindValue(4, sizeBytes);
  if (!insert.exec() || insert.numRowsAffected() != 1)
  {
    const QSqlError insertError = insert.lastError();
    if (insertError.nativeErrorCode() == QStringLiteral("13")
        || insertError.text().contains(
             QStringLiteral("database or disk is full"), Qt::CaseInsensitive))
    {
      m_capacityLimitExceeded = true;
    }
    setError(
      errorMessage,
      QStringLiteral("Cannot append completed Cleanup schedule candidate: %1")
        .arg(insertError.text()));
    insert.finish();
    return false;
  }
  insert.finish();

  ++m_completedRowCount;
  if (canonicalRankable)
  {
    ++m_rankableRowCount;
  }
  else
  {
    ++m_deferredRowCount;
  }
  if (m_completedRowCount % kTransactionRowInterval == 0 && !checkpoint(errorMessage))
  {
    return false;
  }
  return true;
}

bool CleanupScheduleIndex::checkpoint(QString* errorMessage)
{
  if (!m_database.commit())
  {
    const QSqlError commitError = m_database.lastError();
    if (commitError.nativeErrorCode() == QStringLiteral("13")
        || commitError.text().contains(
             QStringLiteral("database or disk is full"), Qt::CaseInsensitive))
    {
      m_capacityLimitExceeded = true;
    }
    setError(errorMessage, commitError.text());
    return false;
  }
  if (!m_database.transaction())
  {
    setError(errorMessage, m_database.lastError().text());
    return false;
  }
  return true;
}

bool CleanupScheduleIndex::appendSyntheticRowsForTesting(
  const qint64 uniqueCohortRows,
  const QVector<qint64>& sameCohortRowsByDevice,
  QString* errorMessage)
{
  if (m_sealed || uniqueCohortRows < 0)
  {
    setError(errorMessage, QStringLiteral("Synthetic Cleanup schedule request is invalid."));
    return false;
  }
  qint64 totalRows = uniqueCohortRows;
  for (const qint64 rows : sameCohortRowsByDevice)
  {
    if (rows < 0 || totalRows > kMaximumSyntheticRows - rows)
    {
      setError(errorMessage, QStringLiteral("Synthetic Cleanup schedule request is too large."));
      return false;
    }
    totalRows += rows;
  }
  if (
    totalRows > kMaximumSyntheticRows
    || m_completedRowCount > std::numeric_limits<qint64>::max() - totalRows)
  {
    setError(errorMessage, QStringLiteral("Synthetic Cleanup schedule request is too large."));
    return false;
  }
  if (totalRows == 0)
  {
    return true;
  }

  const qint64 firstSyntheticOffset = std::numeric_limits<qint64>::max() - totalRows + 1;
  qint64 syntheticOrdinal = 0;
  const auto appendOne = [&](const int deviceSlot, const qint64 sizeBytes) {
    m_insertRankable.bindValue(0, m_completedRowCount);
    m_insertRankable.bindValue(1, firstSyntheticOffset + syntheticOrdinal);
    m_insertRankable.bindValue(2, deviceSlot);
    m_insertRankable.bindValue(3, static_cast<int>(dedup::MediaType::Photo));
    m_insertRankable.bindValue(4, sizeBytes);
    if (!m_insertRankable.exec() || m_insertRankable.numRowsAffected() != 1)
    {
      const QSqlError insertError = m_insertRankable.lastError();
      if (insertError.nativeErrorCode() == QStringLiteral("13")
          || insertError.text().contains(
               QStringLiteral("database or disk is full"), Qt::CaseInsensitive))
      {
        m_capacityLimitExceeded = true;
      }
      setError(errorMessage, insertError.text());
      m_insertRankable.finish();
      return false;
    }
    m_insertRankable.finish();
    ++syntheticOrdinal;
    ++m_completedRowCount;
    ++m_rankableRowCount;
    if (syntheticOrdinal % kSyntheticTransactionRowInterval == 0)
    {
      return checkpoint(errorMessage);
    }
    return true;
  };

  for (qint64 row = 0; row < uniqueCohortRows; ++row)
  {
    if (!appendOne(0, kSyntheticUniqueSizeBase + row))
    {
      return false;
    }
  }
  for (int deviceSlot = 0; deviceSlot < sameCohortRowsByDevice.size(); ++deviceSlot)
  {
    for (qint64 row = 0; row < sameCohortRowsByDevice.at(deviceSlot); ++row)
    {
      if (!appendOne(deviceSlot, kSyntheticSameCohortSize))
      {
        return false;
      }
    }
  }
  return true;
}

bool CleanupScheduleIndex::seal(
  const std::function<bool()>& cancellationRequested,
  const std::function<void(qint64)>& beforeCohortRebuildBatch,
  const std::function<void(qint64)>& beforeMaterializationBatch,
  QString* errorMessage)
{
  if (m_sealed)
  {
    return true;
  }
  m_insertRankable = QSqlQuery();
  m_insertDeferred = QSqlQuery();
  if (cancellationRequested && cancellationRequested())
  {
    return false;
  }
  if (!m_database.commit())
  {
    const QSqlError commitError = m_database.lastError();
    if (commitError.nativeErrorCode() == QStringLiteral("13")
        || commitError.text().contains(
             QStringLiteral("database or disk is full"), Qt::CaseInsensitive))
    {
      m_capacityLimitExceeded = true;
    }
    setError(
      errorMessage,
      QStringLiteral("Cannot seal Cleanup schedule index: %1").arg(commitError.text()));
    return false;
  }

  // QSQLITE does not expose SQLite's progress handler or interrupt support.
  // Build cohort facts with an indexed keyset scan so no GROUP BY query can
  // hold cancellation for an unbounded number of candidates.
  QSqlQuery cohortScan(m_database);
  if (!cohortScan.prepare(QStringLiteral(
        "SELECT sequence, media_type, size_bytes, device_slot FROM schedule_rankable "
        "WHERE (media_type, size_bytes, sequence) > (?, ?, ?) "
        "ORDER BY media_type, size_bytes, sequence LIMIT 256")))
  {
    setError(errorMessage, QStringLiteral("Cannot prepare bounded Cleanup cohort scan."));
    return false;
  }
  m_cohortsByKey.clear();
  m_cohortDeviceFacts.clear();
  const std::size_t boundedReserve = static_cast<std::size_t>(
    qMin(m_rankableRowCount, static_cast<qint64>(m_maxTransientEntries)));
  m_cohortsByKey.reserve(boundedReserve);
  m_cohortDeviceFacts.reserve(boundedReserve);
  qint64 cohortRowsInspected = 0;
  int lastCohortMediaType = 0;
  qint64 lastCohortSize = -1;
  qint64 lastCohortSequence = -1;
  while (cohortRowsInspected < m_rankableRowCount)
  {
    if (beforeCohortRebuildBatch)
    {
      beforeCohortRebuildBatch(cohortRowsInspected);
    }
    if (cancellationRequested && cancellationRequested())
    {
      return false;
    }
    cohortScan.bindValue(0, lastCohortMediaType);
    cohortScan.bindValue(1, lastCohortSize);
    cohortScan.bindValue(2, lastCohortSequence);
    if (!cohortScan.exec())
    {
      setError(errorMessage, cohortScan.lastError().text());
      return false;
    }
    qint64 batchRows = 0;
    while (cohortScan.next())
    {
      const qint64 sequence = cohortScan.value(0).toLongLong();
      const int mediaType = cohortScan.value(1).toInt();
      const qint64 sizeBytes = cohortScan.value(2).toLongLong();
      const int deviceSlot = cohortScan.value(3).toInt();
      const bool keyAdvanced =
        mediaType > lastCohortMediaType
        || (mediaType == lastCohortMediaType && (sizeBytes > lastCohortSize || (sizeBytes == lastCohortSize && sequence > lastCohortSequence)));
      if (
        !keyAdvanced || sequence < 0 || sizeBytes < 0 || deviceSlot < 0
        || (mediaType != static_cast<int>(dedup::MediaType::Photo) && mediaType != static_cast<int>(dedup::MediaType::Video)))
      {
        cohortScan.finish();
        setError(errorMessage, QStringLiteral("Cleanup rankable relation is invalid."));
        return false;
      }
      if (
        m_cohortsByKey.empty() || m_cohortsByKey.back().mediaType != mediaType
        || m_cohortsByKey.back().sizeBytes != sizeBytes)
      {
        if (!transientMetadataWithinBound(
              m_cohortsByKey.size() + 1, m_cohortDeviceFacts.size() + 1))
        {
          m_capacityLimitExceeded = true;
          cohortScan.finish();
          setError(
            errorMessage, QStringLiteral("Cleanup cohort metadata exceeds its memory bound."));
          return false;
        }
        m_cohortsByKey.push_back(
          CleanupCohort{
            .mediaType = mediaType,
            .sizeBytes = sizeBytes,
            .candidateCount = 1,
            .firstSequence = sequence,
            .deviceFactsBegin = m_cohortDeviceFacts.size(),
          });
        m_cohortDeviceFacts.push_back(
          CleanupCohortDeviceFact{.deviceSlot = deviceSlot, .candidateCount = 1});
        m_cohortsByKey.back().deviceFactsCount = 1;
      }
      else
      {
        CleanupCohort& cohort = m_cohortsByKey.back();
        ++cohort.candidateCount;
        auto deviceFact = std::find_if(
          m_cohortDeviceFacts.begin() + static_cast<std::ptrdiff_t>(cohort.deviceFactsBegin),
          m_cohortDeviceFacts.begin()
            + static_cast<std::ptrdiff_t>(cohort.deviceFactsBegin + cohort.deviceFactsCount),
          [deviceSlot](const CleanupCohortDeviceFact& fact) {
            return fact.deviceSlot == deviceSlot;
          });
        if (
          deviceFact
          == m_cohortDeviceFacts.begin()
               + static_cast<std::ptrdiff_t>(cohort.deviceFactsBegin + cohort.deviceFactsCount))
        {
          if (!transientMetadataWithinBound(
                m_cohortsByKey.size(), m_cohortDeviceFacts.size() + 1))
          {
            m_capacityLimitExceeded = true;
            cohortScan.finish();
            setError(
              errorMessage, QStringLiteral("Cleanup cohort metadata exceeds its memory bound."));
            return false;
          }
          m_cohortDeviceFacts.push_back(
            CleanupCohortDeviceFact{.deviceSlot = deviceSlot, .candidateCount = 1});
          ++m_cohortsByKey.back().deviceFactsCount;
        }
        else
        {
          ++deviceFact->candidateCount;
        }
      }
      lastCohortMediaType = mediaType;
      lastCohortSize = sizeBytes;
      lastCohortSequence = sequence;
      ++cohortRowsInspected;
      ++batchRows;
    }
    cohortScan.finish();
    if (batchRows == 0)
    {
      setError(errorMessage, QStringLiteral("Cleanup rankable relation lost candidate rows."));
      return false;
    }
  }
  if (cancellationRequested && cancellationRequested())
  {
    return false;
  }
  if (!m_database.transaction())
  {
    setError(errorMessage, m_database.lastError().text());
    return false;
  }

  qint64 materializationWork = 0;
  const auto materializationCheckpoint = [&]() {
    if (beforeMaterializationBatch)
    {
      beforeMaterializationBatch(materializationWork);
    }
    return !(cancellationRequested && cancellationRequested());
  };
  const auto accountMaterializationWork = [&]() {
    ++materializationWork;
    return materializationWork % kMaterializationWorkInterval != 0 || materializationCheckpoint();
  };
  if (!materializationCheckpoint())
  {
    m_database.rollback();
    return false;
  }

  // Stable bottom-up merge sorting keeps every cancellation interval
  // bounded. The key-order vector is transient and contains no locators.
  std::vector<std::size_t> cohortOrder;
  cohortOrder.reserve(m_cohortsByKey.size());
  for (std::size_t index = 0; index < m_cohortsByKey.size(); ++index)
  {
    cohortOrder.push_back(index);
    if (!accountMaterializationWork())
    {
      m_database.rollback();
      return false;
    }
  }
  std::vector<std::size_t> mergeScratch(cohortOrder.size());
  if (cancellationRequested && cancellationRequested())
  {
    m_database.rollback();
    return false;
  }
  bool sourceIsCohortOrder = true;
  for (std::size_t width = 1; width < cohortOrder.size();)
  {
    const std::vector<std::size_t>& source = sourceIsCohortOrder ? cohortOrder : mergeScratch;
    std::vector<std::size_t>& target = sourceIsCohortOrder ? mergeScratch : cohortOrder;
    for (std::size_t left = 0; left < source.size(); left += width * 2)
    {
      const std::size_t middle = qMin(left + width, source.size());
      const std::size_t right = qMin(left + (width * 2), source.size());
      std::size_t first = left;
      std::size_t second = middle;
      std::size_t output = left;
      while (first < middle || second < right)
      {
        if (!accountMaterializationWork())
        {
          m_database.rollback();
          return false;
        }
        const bool takeFirst =
          second >= right
          || (first < middle
              && !cohortPrecedes(
                m_cohortsByKey.at(source.at(second)),
                m_cohortsByKey.at(source.at(first))));
        target.at(output++) = source.at(takeFirst ? first++ : second++);
      }
    }
    sourceIsCohortOrder = !sourceIsCohortOrder;
    if (width > cohortOrder.size() / 2)
    {
      break;
    }
    width *= 2;
  }
  if (!sourceIsCohortOrder)
  {
    cohortOrder.swap(mergeScratch);
  }

  qint64 nextPriorityBase = 0;
  for (const std::size_t cohortIndex : cohortOrder)
  {
    CleanupCohort& cohort = m_cohortsByKey.at(cohortIndex);
    if (
      cohort.candidateCount <= 0
      || nextPriorityBase > std::numeric_limits<qint64>::max() - cohort.candidateCount)
    {
      m_database.rollback();
      setError(errorMessage, QStringLiteral("Cleanup cohort rank overflowed."));
      return false;
    }
    cohort.priorityBase = nextPriorityBase;
    nextPriorityBase += cohort.candidateCount;
    if (!accountMaterializationWork())
    {
      m_database.rollback();
      return false;
    }
  }
  if (nextPriorityBase != m_rankableRowCount)
  {
    m_database.rollback();
    setError(errorMessage, QStringLiteral("Cleanup cohort ranking lost candidate rows."));
    return false;
  }

  QSqlQuery rankableRows(m_database);
  QSqlQuery insertRanked(m_database);
  if (
    !rankableRows.prepare(QStringLiteral(
      "SELECT sequence, spool_offset, device_slot, media_type, size_bytes "
      "FROM schedule_rankable WHERE sequence > ? ORDER BY sequence LIMIT 256"))
    || !insertRanked.prepare(QStringLiteral(
      "INSERT INTO schedule_priority(sequence, spool_offset, device_slot, media_type, "
      "size_bytes) "
      "VALUES(?, ?, ?, ?, ?)")))
  {
    m_database.rollback();
    setError(errorMessage, QStringLiteral("Cannot prepare Cleanup schedule materialization."));
    return false;
  }

  qint64 materializedRows = 0;
  qint64 lastRankableSequence = -1;
  while (materializedRows < m_rankableRowCount)
  {
    if (cancellationRequested && cancellationRequested())
    {
      m_database.rollback();
      return false;
    }
    rankableRows.bindValue(0, lastRankableSequence);
    if (!rankableRows.exec())
    {
      m_database.rollback();
      setError(errorMessage, rankableRows.lastError().text());
      return false;
    }
    qint64 batchRows = 0;
    while (rankableRows.next())
    {
      const CleanupScheduleEntry entry = entryFromQuery(rankableRows);
      if (entry.sequence <= lastRankableSequence || entry.deviceSlot < 0)
      {
        rankableRows.finish();
        m_database.rollback();
        setError(errorMessage, QStringLiteral("Cleanup rankable sequence is invalid."));
        return false;
      }
      lastRankableSequence = entry.sequence;
      CleanupCohort* cohort = findCohort(entry.mediaType, entry.sizeBytes);
      if (cohort == nullptr || cohort->priorityBase < 0)
      {
        rankableRows.finish();
        m_database.rollback();
        setError(errorMessage, QStringLiteral("Cleanup row has no ranked cohort."));
        return false;
      }
      auto deviceFact = std::find_if(
        m_cohortDeviceFacts.begin() + static_cast<std::ptrdiff_t>(cohort->deviceFactsBegin),
        m_cohortDeviceFacts.begin()
          + static_cast<std::ptrdiff_t>(cohort->deviceFactsBegin + cohort->deviceFactsCount),
        [&](const CleanupCohortDeviceFact& fact) { return fact.deviceSlot == entry.deviceSlot; });
      const auto deviceFactsEnd =
        m_cohortDeviceFacts.begin()
        + static_cast<std::ptrdiff_t>(cohort->deviceFactsBegin + cohort->deviceFactsCount);
      if (deviceFact == deviceFactsEnd || deviceFact->emittedCount >= deviceFact->candidateCount)
      {
        rankableRows.finish();
        m_database.rollback();
        setError(errorMessage, QStringLiteral("Cleanup row has an invalid device cohort."));
        return false;
      }

      const qint64 deviceOrdinal = deviceFact->emittedCount;
      qint64 cohortPriorityOffset = 0;
      for (auto fact =
             m_cohortDeviceFacts.begin() + static_cast<std::ptrdiff_t>(cohort->deviceFactsBegin);
           fact != deviceFactsEnd;
           ++fact)
      {
        cohortPriorityOffset += qMin(fact->candidateCount, deviceOrdinal);
      }
      for (auto fact =
             m_cohortDeviceFacts.begin() + static_cast<std::ptrdiff_t>(cohort->deviceFactsBegin);
           fact != deviceFact;
           ++fact)
      {
        if (fact->candidateCount > deviceOrdinal)
        {
          ++cohortPriorityOffset;
        }
      }
      if (
        cohortPriorityOffset < 0 || cohortPriorityOffset >= cohort->candidateCount
        || cohort->priorityBase > std::numeric_limits<qint64>::max() - cohortPriorityOffset)
      {
        rankableRows.finish();
        m_database.rollback();
        setError(errorMessage, QStringLiteral("Cleanup device round-robin overflowed."));
        return false;
      }
      insertRanked.bindValue(0, cohort->priorityBase + cohortPriorityOffset);
      insertRanked.bindValue(1, entry.spoolOffset);
      insertRanked.bindValue(2, entry.deviceSlot);
      insertRanked.bindValue(3, entry.mediaType);
      insertRanked.bindValue(4, entry.sizeBytes);
      if (!insertRanked.exec() || insertRanked.numRowsAffected() != 1)
      {
        const QSqlError insertError = insertRanked.lastError();
        if (insertError.nativeErrorCode() == QStringLiteral("13")
            || insertError.text().contains(
                 QStringLiteral("database or disk is full"), Qt::CaseInsensitive))
        {
          m_capacityLimitExceeded = true;
        }
        rankableRows.finish();
        m_database.rollback();
        setError(errorMessage, insertError.text());
        insertRanked.finish();
        return false;
      }
      insertRanked.finish();
      ++deviceFact->emittedCount;
      ++materializedRows;
      ++batchRows;
      if (!accountMaterializationWork())
      {
        rankableRows.finish();
        m_database.rollback();
        return false;
      }
    }
    rankableRows.finish();
    if (batchRows == 0)
    {
      m_database.rollback();
      setError(
        errorMessage, QStringLiteral("Cleanup priority materialization lost rankable rows."));
      return false;
    }
  }
  if (materializedRows != m_rankableRowCount)
  {
    m_database.rollback();
    setError(
      errorMessage, QStringLiteral("Cleanup priority materialization lost rankable rows."));
    return false;
  }
  if (cancellationRequested && cancellationRequested())
  {
    m_database.rollback();
    return false;
  }
  if (!m_database.commit())
  {
    m_database.rollback();
    setError(errorMessage, m_database.lastError().text());
    return false;
  }
  m_takePriority = QSqlQuery(m_database);
  m_takeAgingSpoolBatch = QSqlQuery(m_database);
  m_takeDeferred = QSqlQuery(m_database);
  m_removePriority = QSqlQuery(m_database);
  if (
    !m_takePriority.prepare(QStringLiteral(
      "SELECT sequence, spool_offset, device_slot, media_type, size_bytes "
      "FROM schedule_priority ORDER BY sequence LIMIT 31"))
    || !m_takeAgingSpoolBatch.prepare(QStringLiteral(
      "SELECT sequence, spool_offset, device_slot, media_type, size_bytes "
      "FROM schedule_priority INDEXED BY idx_cleanup_priority_age "
      "WHERE spool_offset > ? ORDER BY spool_offset LIMIT 256"))
    || !m_takeDeferred.prepare(QStringLiteral(
      "SELECT sequence, spool_offset, device_slot, media_type, size_bytes "
      "FROM schedule_deferred WHERE sequence > ? ORDER BY sequence LIMIT 32"))
    || !m_removePriority.prepare(
      QStringLiteral("DELETE FROM schedule_priority WHERE sequence = ?")))
  {
    setError(errorMessage, QStringLiteral("Cannot prepare bounded Cleanup schedule replay."));
    return false;
  }
  m_remainingPriorityRows = m_rankableRowCount;
  m_remainingDeferredRows = m_deferredRowCount;
  m_sealed = true;
  return true;
}

bool CleanupScheduleIndex::takeNextBatch(
  QVector<CleanupScheduleEntry>* entries,
  const std::function<bool()>& cancellationRequested,
  const std::function<void(qint64)>& observeAgingRowsInspected,
  QString* errorMessage)
{
  if (entries == nullptr || !m_sealed)
  {
    setError(errorMessage, QStringLiteral("Cleanup schedule replay is not ready."));
    return false;
  }
  entries->clear();
  if (m_remainingPriorityRows == 0 && m_remainingDeferredRows == 0)
  {
    return true;
  }
  if (!m_database.transaction())
  {
    setError(errorMessage, m_database.lastError().text());
    return false;
  }
  if (cancellationRequested && cancellationRequested())
  {
    m_database.rollback();
    return false;
  }

  if (m_remainingPriorityRows == 0)
  {
    m_takeDeferred.bindValue(0, m_deferredSequenceCursor);
    if (!m_takeDeferred.exec())
    {
      m_database.rollback();
      setError(errorMessage, m_takeDeferred.lastError().text());
      return false;
    }
    while (m_takeDeferred.next())
    {
      entries->push_back(entryFromQuery(m_takeDeferred));
    }
    m_takeDeferred.finish();
    if (entries->isEmpty() || entries->size() > m_remainingDeferredRows)
    {
      m_database.rollback();
      setError(errorMessage, QStringLiteral("Cleanup deferred relation lost candidate rows."));
      return false;
    }
    const qint64 nextCursor = entries->last().sequence;
    if (!m_database.commit())
    {
      m_database.rollback();
      setError(errorMessage, m_database.lastError().text());
      return false;
    }
    m_deferredSequenceCursor = nextCursor;
    m_remainingDeferredRows -= entries->size();
    return true;
  }

  if (!m_takePriority.exec())
  {
    m_database.rollback();
    setError(errorMessage, m_takePriority.lastError().text());
    return false;
  }
  while (m_takePriority.next())
  {
    CleanupScheduleEntry entry = entryFromQuery(m_takePriority);
    entry.cohortCount = cohortCountFor(entry.mediaType, entry.sizeBytes);
    entries->push_back(entry);
  }
  m_takePriority.finish();
  if (entries->isEmpty() || entries->size() > m_remainingPriorityRows)
  {
    m_database.rollback();
    setError(errorMessage, QStringLiteral("Cleanup priority relation lost candidate rows."));
    return false;
  }
  const CleanupScheduleEntry priorityTail = entries->last();
  const qsizetype priorityDispatchCount = entries->size();
  if (!removeEntries(*entries, errorMessage))
  {
    m_database.rollback();
    return false;
  }

  // After each complete 31-row natural dispatch, force the oldest candidate
  // whose transient cohort rank is truly lower than the 31st row. Comparing
  // with the tail (rather than the batch leader) prevents a long middle
  // cohort already represented in the natural 31 from masquerading as the
  // aged row. The monotonically increasing spool cursor visits every
  // remaining row at most once. Rows skipped because they match the tail
  // must be consumed by the priority index before that cohort can cease to
  // be the natural tail, so a sealed deletion-only queue never wraps.
  if (
    priorityDispatchCount == kPriorityDispatchCount
    && m_remainingPriorityRows > priorityDispatchCount)
  {
    bool agingSearchFinished = false;
    while (!agingSearchFinished)
    {
      if (cancellationRequested && cancellationRequested())
      {
        m_database.rollback();
        return false;
      }
      m_takeAgingSpoolBatch.bindValue(0, m_agingSpoolCursor);
      if (!m_takeAgingSpoolBatch.exec())
      {
        m_database.rollback();
        setError(errorMessage, m_takeAgingSpoolBatch.lastError().text());
        return false;
      }

      qint64 inspectedInBatch = 0;
      std::optional<CleanupScheduleEntry> agedEntry;
      while (m_takeAgingSpoolBatch.next())
      {
        if (cancellationRequested && cancellationRequested())
        {
          m_takeAgingSpoolBatch.finish();
          m_database.rollback();
          return false;
        }
        CleanupScheduleEntry candidate = entryFromQuery(m_takeAgingSpoolBatch);
        candidate.cohortCount = cohortCountFor(candidate.mediaType, candidate.sizeBytes);
        m_agingSpoolCursor = candidate.spoolOffset;
        ++inspectedInBatch;
        ++m_agingRowsInspected;
        if (isTrulyLowerPriority(candidate, priorityTail))
        {
          agedEntry = candidate;
          break;
        }
      }
      m_takeAgingSpoolBatch.finish();
      if (observeAgingRowsInspected)
      {
        observeAgingRowsInspected(m_agingRowsInspected);
      }
      if (agedEntry.has_value())
      {
        entries->push_back(*agedEntry);
        const QVector<CleanupScheduleEntry> agedEntries{*agedEntry};
        if (!removeEntries(agedEntries, errorMessage))
        {
          m_database.rollback();
          return false;
        }
        agingSearchFinished = true;
      }
      else if (inspectedInBatch < kAgingSequenceBatchSize)
      {
        agingSearchFinished = true;
      }
    }
  }

  if (!m_database.commit())
  {
    m_database.rollback();
    setError(errorMessage, m_database.lastError().text());
    return false;
  }
  if (entries->size() > m_remainingPriorityRows)
  {
    setError(errorMessage, QStringLiteral("Cleanup schedule index row count is invalid."));
    return false;
  }
  m_remainingPriorityRows -= entries->size();
  return true;
}

bool
  CleanupScheduleIndex::validateForReplay(const std::function<bool()>& cancellationRequested, QString* errorMessage)
{
  if (!m_sealed)
  {
    setError(errorMessage, QStringLiteral("Cleanup schedule replay is not sealed."));
    return false;
  }

  struct EntryCursor final
  {
    explicit EntryCursor(const QSqlDatabase& database) : query(database)
    {}

    QSqlQuery query;
    QVector<CleanupScheduleEntry> rows;
    qsizetype next = 0;
    qint64 key = -1;
    bool exhausted = false;
  };
  const auto prepareCursor =
    [&](EntryCursor* cursor, const QString& relation, const QString& key) {
      return cursor != nullptr
             && cursor->query.prepare(
               QStringLiteral(
                 "SELECT sequence, spool_offset, device_slot, media_type, size_bytes FROM %1 "
                 "WHERE %2 > ? ORDER BY %2 LIMIT 256")
                 .arg(relation, key));
    };
  const auto ensureCursor = [&](EntryCursor* cursor, const bool bySpoolOffset) {
    if (cursor == nullptr)
    {
      setError(errorMessage, QStringLiteral("Cleanup validation cursor is invalid."));
      return false;
    }
    if (cursor->next < cursor->rows.size() || cursor->exhausted)
    {
      return true;
    }
    if (cancellationRequested && cancellationRequested())
    {
      return false;
    }
    cursor->rows.clear();
    cursor->next = 0;
    cursor->query.bindValue(0, cursor->key);
    if (!cursor->query.exec())
    {
      setError(errorMessage, cursor->query.lastError().text());
      return false;
    }
    qint64 previousKey = cursor->key;
    while (cursor->query.next())
    {
      const CleanupScheduleEntry entry = entryFromQuery(cursor->query);
      const qint64 nextKey = bySpoolOffset ? entry.spoolOffset : entry.sequence;
      if (nextKey <= previousKey)
      {
        cursor->query.finish();
        setError(errorMessage, QStringLiteral("Cleanup validation order is invalid."));
        return false;
      }
      previousKey = nextKey;
      cursor->rows.push_back(entry);
      if (cancellationRequested && cancellationRequested())
      {
        cursor->query.finish();
        return false;
      }
    }
    cursor->query.finish();
    cursor->key = previousKey;
    cursor->exhausted = cursor->rows.size() < kValidationBatchSize;
    return true;
  };
  const auto basicEntryIsValid = [](const CleanupScheduleEntry& entry) {
    return entry.sequence >= 0 && entry.spoolOffset >= 0 && entry.deviceSlot >= 0
           && entry.sizeBytes >= 0
           && (entry.mediaType == static_cast<int>(dedup::MediaType::Photo) || entry.mediaType == static_cast<int>(dedup::MediaType::Video));
  };
  const auto hasValidationError = [&]() {
    return errorMessage != nullptr && !errorMessage->isEmpty();
  };
  const auto hasRow = [&](EntryCursor* cursor, const bool bySpoolOffset) {
    return ensureCursor(cursor, bySpoolOffset) && cursor->next < cursor->rows.size();
  };
  const auto consumeRow = [](EntryCursor* cursor) {
    const CleanupScheduleEntry entry = cursor->rows.at(cursor->next++);
    if (cursor->next >= cursor->rows.size())
    {
      cursor->rows.clear();
      cursor->next = 0;
    }
    return entry;
  };

  // Merge the two immutable completed relations by Deduplicate sequence.
  // Their primary-key scans are independently bounded; no UNION sort or
  // aggregate can monopolize this thread.
  EntryCursor rankableSequence(m_database);
  EntryCursor deferredSequence(m_database);
  if (
    !prepareCursor(
      &rankableSequence, QStringLiteral("schedule_rankable"), QStringLiteral("sequence"))
    || !prepareCursor(
      &deferredSequence, QStringLiteral("schedule_deferred"), QStringLiteral("sequence")))
  {
    setError(errorMessage, QStringLiteral("Cleanup completed-row validation is unavailable."));
    return false;
  }
  qint64 validatedCompletedRows = 0;
  qint64 validatedRankableRows = 0;
  qint64 validatedDeferredRows = 0;
  while (validatedCompletedRows < m_completedRowCount)
  {
    const bool rankableReady = hasRow(&rankableSequence, false);
    if (hasValidationError() || (cancellationRequested && cancellationRequested()))
    {
      return false;
    }
    const bool deferredReady = hasRow(&deferredSequence, false);
    if (hasValidationError() || (cancellationRequested && cancellationRequested()))
    {
      return false;
    }
    if (!rankableReady && !deferredReady)
    {
      setError(errorMessage, QStringLiteral("Cleanup schedule index lost candidate rows."));
      return false;
    }
    if (
      rankableReady && deferredReady
      && rankableSequence.rows.at(rankableSequence.next).sequence
           == deferredSequence.rows.at(deferredSequence.next).sequence)
    {
      setError(errorMessage, QStringLiteral("Cleanup schedule sequence is duplicated."));
      return false;
    }
    const bool takeRankable =
      rankableReady
      && (!deferredReady
          || rankableSequence.rows.at(rankableSequence.next).sequence
               < deferredSequence.rows.at(deferredSequence.next).sequence);
    const CleanupScheduleEntry entry =
      consumeRow(takeRankable ? &rankableSequence : &deferredSequence);
    if (!basicEntryIsValid(entry) || entry.sequence != validatedCompletedRows)
    {
      setError(errorMessage, QStringLiteral("Cleanup schedule index lost candidate rows."));
      return false;
    }
    ++validatedCompletedRows;
    if (takeRankable)
    {
      ++validatedRankableRows;
    }
    else
    {
      ++validatedDeferredRows;
    }
  }
  const bool extraRankableSequence = hasRow(&rankableSequence, false);
  if (hasValidationError() || (cancellationRequested && cancellationRequested()))
  {
    return false;
  }
  const bool extraDeferredSequence = hasRow(&deferredSequence, false);
  if (hasValidationError() || (cancellationRequested && cancellationRequested()))
  {
    return false;
  }
  if (
    validatedRankableRows != m_rankableRowCount || validatedDeferredRows != m_deferredRowCount
    || extraRankableSequence || extraDeferredSequence)
  {
    if (!hasValidationError() && !(cancellationRequested && cancellationRequested()))
    {
      setError(errorMessage, QStringLiteral("Cleanup schedule index lost candidate rows."));
    }
    return false;
  }

  // Merge the two locator-free relations by their unique spool offsets to
  // catch cross-relation duplicates without GROUP BY.
  EntryCursor rankableOffset(m_database);
  EntryCursor deferredOffset(m_database);
  if (
    !prepareCursor(
      &rankableOffset, QStringLiteral("schedule_rankable"), QStringLiteral("spool_offset"))
    || !prepareCursor(
      &deferredOffset, QStringLiteral("schedule_deferred"), QStringLiteral("spool_offset")))
  {
    setError(errorMessage, QStringLiteral("Cleanup offset validation is unavailable."));
    return false;
  }
  qint64 validatedOffsets = 0;
  qint64 previousOffset = -1;
  while (validatedOffsets < m_completedRowCount)
  {
    const bool rankableReady = hasRow(&rankableOffset, true);
    if (hasValidationError() || (cancellationRequested && cancellationRequested()))
    {
      return false;
    }
    const bool deferredReady = hasRow(&deferredOffset, true);
    if (hasValidationError() || (cancellationRequested && cancellationRequested()))
    {
      return false;
    }
    if (!rankableReady && !deferredReady)
    {
      setError(errorMessage, QStringLiteral("Cleanup schedule index lost candidate offsets."));
      return false;
    }
    const qint64 rankableKey = rankableReady
                                 ? rankableOffset.rows.at(rankableOffset.next).spoolOffset
                                 : std::numeric_limits<qint64>::max();
    const qint64 deferredKey = deferredReady
                                 ? deferredOffset.rows.at(deferredOffset.next).spoolOffset
                                 : std::numeric_limits<qint64>::max();
    if (rankableReady && deferredReady && rankableKey == deferredKey)
    {
      setError(errorMessage, QStringLiteral("Cleanup schedule offset is duplicated."));
      return false;
    }
    const bool takeRankable = rankableReady && (!deferredReady || rankableKey < deferredKey);
    const CleanupScheduleEntry entry =
      consumeRow(takeRankable ? &rankableOffset : &deferredOffset);
    if (!basicEntryIsValid(entry) || entry.spoolOffset <= previousOffset)
    {
      setError(errorMessage, QStringLiteral("Cleanup schedule index lost candidate offsets."));
      return false;
    }
    previousOffset = entry.spoolOffset;
    ++validatedOffsets;
  }
  const bool extraRankableOffset = hasRow(&rankableOffset, true);
  if (hasValidationError() || (cancellationRequested && cancellationRequested()))
  {
    return false;
  }
  const bool extraDeferredOffset = hasRow(&deferredOffset, true);
  if (hasValidationError() || (cancellationRequested && cancellationRequested()))
  {
    return false;
  }
  if (extraRankableOffset || extraDeferredOffset)
  {
    if (!hasValidationError() && !(cancellationRequested && cancellationRequested()))
    {
      setError(errorMessage, QStringLiteral("Cleanup schedule index lost candidate offsets."));
    }
    return false;
  }

  for (std::size_t index = 0; index < m_cohortDeviceFacts.size(); ++index)
  {
    m_cohortDeviceFacts[index].emittedCount = 0;
    if (
      index % static_cast<std::size_t>(kValidationBatchSize) == 0 && cancellationRequested
      && cancellationRequested())
    {
      return false;
    }
  }

  EntryCursor prioritySequence(m_database);
  if (!prepareCursor(
        &prioritySequence, QStringLiteral("schedule_priority"), QStringLiteral("sequence")))
  {
    setError(errorMessage, QStringLiteral("Cleanup priority validation is unavailable."));
    return false;
  }
  qint64 validatedPriorityRows = 0;
  const CleanupCohort* previousCohort = nullptr;
  while (validatedPriorityRows < m_rankableRowCount)
  {
    if (!hasRow(&prioritySequence, false))
    {
      if (!hasValidationError() && !(cancellationRequested && cancellationRequested()))
      {
        setError(errorMessage, QStringLiteral("Cleanup priority relation lost candidate rows."));
      }
      return false;
    }
    const CleanupScheduleEntry entry = consumeRow(&prioritySequence);
    CleanupCohort* cohort = findCohort(entry.mediaType, entry.sizeBytes);
    if (
      !basicEntryIsValid(entry) || entry.sequence != validatedPriorityRows || cohort == nullptr
      || (previousCohort != nullptr && previousCohort != cohort && cohortPrecedes(*cohort, *previousCohort)))
    {
      setError(errorMessage, QStringLiteral("Cleanup priority relation lost candidate rows."));
      return false;
    }
    auto deviceFact = std::find_if(
      m_cohortDeviceFacts.begin() + static_cast<std::ptrdiff_t>(cohort->deviceFactsBegin),
      m_cohortDeviceFacts.begin()
        + static_cast<std::ptrdiff_t>(cohort->deviceFactsBegin + cohort->deviceFactsCount),
      [&](const CleanupCohortDeviceFact& fact) { return fact.deviceSlot == entry.deviceSlot; });
    const auto deviceFactsEnd =
      m_cohortDeviceFacts.begin()
      + static_cast<std::ptrdiff_t>(cohort->deviceFactsBegin + cohort->deviceFactsCount);
    if (deviceFact == deviceFactsEnd || deviceFact->emittedCount >= deviceFact->candidateCount)
    {
      setError(errorMessage, QStringLiteral("Cleanup priority device order is invalid."));
      return false;
    }
    const qint64 deviceOrdinal = deviceFact->emittedCount;
    qint64 expectedOffset = 0;
    for (auto fact =
           m_cohortDeviceFacts.begin() + static_cast<std::ptrdiff_t>(cohort->deviceFactsBegin);
         fact != deviceFactsEnd;
         ++fact)
    {
      expectedOffset += qMin(fact->candidateCount, deviceOrdinal);
    }
    for (auto fact =
           m_cohortDeviceFacts.begin() + static_cast<std::ptrdiff_t>(cohort->deviceFactsBegin);
         fact != deviceFact;
         ++fact)
    {
      if (fact->candidateCount > deviceOrdinal)
      {
        ++expectedOffset;
      }
    }
    if (entry.sequence != cohort->priorityBase + expectedOffset)
    {
      setError(errorMessage, QStringLiteral("Cleanup priority device order is invalid."));
      return false;
    }
    ++deviceFact->emittedCount;
    previousCohort = cohort;
    ++validatedPriorityRows;
  }
  const bool extraPrioritySequence = hasRow(&prioritySequence, false);
  if (hasValidationError() || (cancellationRequested && cancellationRequested()))
  {
    return false;
  }
  if (extraPrioritySequence)
  {
    if (!hasValidationError() && !(cancellationRequested && cancellationRequested()))
    {
      setError(errorMessage, QStringLiteral("Cleanup priority relation has extra rows."));
    }
    return false;
  }

  // Finally compare the immutable rankable relation with the materialized
  // priority relation by unique spool offset. This proves exact content
  // equivalence without a join or aggregate.
  EntryCursor rankableContent(m_database);
  EntryCursor priorityContent(m_database);
  if (
    !prepareCursor(
      &rankableContent, QStringLiteral("schedule_rankable"), QStringLiteral("spool_offset"))
    || !prepareCursor(
      &priorityContent, QStringLiteral("schedule_priority"), QStringLiteral("spool_offset")))
  {
    setError(errorMessage, QStringLiteral("Cleanup content validation is unavailable."));
    return false;
  }
  qint64 validatedContentRows = 0;
  while (validatedContentRows < m_rankableRowCount)
  {
    if (!hasRow(&rankableContent, true) || !hasRow(&priorityContent, true))
    {
      if (!hasValidationError() && !(cancellationRequested && cancellationRequested()))
      {
        setError(errorMessage, QStringLiteral("Cleanup priority content is incomplete."));
      }
      return false;
    }
    const CleanupScheduleEntry rankable = consumeRow(&rankableContent);
    const CleanupScheduleEntry priority = consumeRow(&priorityContent);
    if (
      rankable.spoolOffset != priority.spoolOffset || rankable.deviceSlot != priority.deviceSlot
      || rankable.mediaType != priority.mediaType || rankable.sizeBytes != priority.sizeBytes)
    {
      setError(errorMessage, QStringLiteral("Cleanup priority content does not match."));
      return false;
    }
    ++validatedContentRows;
  }
  const bool extraRankableContent = hasRow(&rankableContent, true);
  if (hasValidationError() || (cancellationRequested && cancellationRequested()))
  {
    return false;
  }
  const bool extraPriorityContent = hasRow(&priorityContent, true);
  if (hasValidationError() || (cancellationRequested && cancellationRequested()))
  {
    return false;
  }
  if (extraRankableContent || extraPriorityContent)
  {
    if (!hasValidationError() && !(cancellationRequested && cancellationRequested()))
    {
      setError(errorMessage, QStringLiteral("Cleanup priority content has extra rows."));
    }
    return false;
  }
  return true;
}

QString CleanupScheduleIndex::databasePath() const
{
  return m_databasePath;
}

CleanupScheduleEntry CleanupScheduleIndex::entryFromQuery(const QSqlQuery& query)
{
  return CleanupScheduleEntry{
    .sequence = query.value(0).toLongLong(),
    .spoolOffset = query.value(1).toLongLong(),
    .sizeBytes = query.value(4).toLongLong(),
    .deviceSlot = query.value(2).toInt(),
    .mediaType = query.value(3).toInt(),
    .cohortCount = 1,
  };
}

qint64
  CleanupScheduleIndex::priorityScore(const qint64 sizeBytes, const qint64 candidateCount) noexcept
{
  const qint64 duplicateCount = qMax<qint64>(0, candidateCount - 1);
  if (duplicateCount == 0)
  {
    return 0;
  }
  return sizeBytes > std::numeric_limits<qint64>::max() / duplicateCount
           ? std::numeric_limits<qint64>::max()
           : sizeBytes * duplicateCount;
}

bool
  CleanupScheduleIndex::cohortPrecedes(const CleanupCohort& candidate, const CleanupCohort& reference) noexcept
{
  const int candidateClass = candidate.candidateCount > 1 ? 0 : 1;
  const int referenceClass = reference.candidateCount > 1 ? 0 : 1;
  if (candidateClass != referenceClass)
  {
    return candidateClass < referenceClass;
  }
  const qint64 candidateScore = priorityScore(candidate.sizeBytes, candidate.candidateCount);
  const qint64 referenceScore = priorityScore(reference.sizeBytes, reference.candidateCount);
  if (candidateScore != referenceScore)
  {
    return candidateScore > referenceScore;
  }
  if (candidate.sizeBytes != reference.sizeBytes)
  {
    return candidate.sizeBytes > reference.sizeBytes;
  }
  if (candidate.firstSequence != reference.firstSequence)
  {
    return candidate.firstSequence < reference.firstSequence;
  }
  return candidate.mediaType < reference.mediaType;
}

CleanupCohort* CleanupScheduleIndex::findCohort(const int mediaType, const qint64 sizeBytes)
{
  const auto cohort = std::lower_bound(
    m_cohortsByKey.begin(),
    m_cohortsByKey.end(),
    std::pair{mediaType, sizeBytes},
    [](const CleanupCohort& candidate, const std::pair<int, qint64>& key) {
      return candidate.mediaType < key.first
             || (candidate.mediaType == key.first && candidate.sizeBytes < key.second);
    });
  return cohort != m_cohortsByKey.end() && cohort->mediaType == mediaType
             && cohort->sizeBytes == sizeBytes
           ? std::addressof(*cohort)
           : nullptr;
}

const CleanupCohort* CleanupScheduleIndex::findCohort(const int mediaType, const qint64 sizeBytes) const
{
  const auto cohort = std::lower_bound(
    m_cohortsByKey.cbegin(),
    m_cohortsByKey.cend(),
    std::pair{mediaType, sizeBytes},
    [](const CleanupCohort& candidate, const std::pair<int, qint64>& key) {
      return candidate.mediaType < key.first
             || (candidate.mediaType == key.first && candidate.sizeBytes < key.second);
    });
  return cohort != m_cohortsByKey.cend() && cohort->mediaType == mediaType
             && cohort->sizeBytes == sizeBytes
           ? std::addressof(*cohort)
           : nullptr;
}

qint64 CleanupScheduleIndex::cohortCountFor(const int mediaType, const qint64 sizeBytes) const
{
  const CleanupCohort* cohort = findCohort(mediaType, sizeBytes);
  return cohort != nullptr ? cohort->candidateCount : 0;
}

bool CleanupScheduleIndex::isTrulyLowerPriority(
  const CleanupScheduleEntry& candidate, const CleanupScheduleEntry& reference) const
{
  const CleanupCohort* candidateCohort = findCohort(candidate.mediaType, candidate.sizeBytes);
  const CleanupCohort* referenceCohort = findCohort(reference.mediaType, reference.sizeBytes);
  return candidateCohort != nullptr && referenceCohort != nullptr
         && candidateCohort != referenceCohort
         && cohortPrecedes(*referenceCohort, *candidateCohort);
}

bool CleanupScheduleIndex::capacityLimitExceeded() const noexcept
{
  return m_capacityLimitExceeded;
}

qint64 CleanupScheduleIndex::effectiveMaxPageCount() const noexcept
{
  return m_effectiveMaxPageCount;
}

void CleanupScheduleIndex::setMaxPageCountForTesting(const qint64 maxPageCount) noexcept
{
  m_maxPageCount = qMax<qint64>(1, maxPageCount);
}

void CleanupScheduleIndex::setMaxTransientEntriesForTesting(const std::size_t maxEntries) noexcept
{
  m_maxTransientEntries = (std::max)(std::size_t{1}, maxEntries);
}

bool CleanupScheduleIndex::transientMetadataWithinBound(
  const std::size_t cohortCount, const std::size_t deviceFactCount) const noexcept
{
  constexpr std::size_t cohortBytes = sizeof(CleanupCohort) + (2 * sizeof(std::size_t));
  if (
    cohortCount > m_maxTransientEntries || deviceFactCount > m_maxTransientEntries
    || cohortCount > kMaximumTransientMetadataBytes / cohortBytes
    || deviceFactCount > kMaximumTransientMetadataBytes / sizeof(CleanupCohortDeviceFact))
  {
    return false;
  }
  const std::size_t bytes =
    cohortCount * cohortBytes + deviceFactCount * sizeof(CleanupCohortDeviceFact);
  return bytes <= kMaximumTransientMetadataBytes;
}

bool
  CleanupScheduleIndex::removeEntries(const QVector<CleanupScheduleEntry>& entries, QString* errorMessage)
{
  for (const CleanupScheduleEntry& entry : entries)
  {
    m_removePriority.bindValue(0, entry.sequence);
    if (!m_removePriority.exec() || m_removePriority.numRowsAffected() != 1)
    {
      setError(
        errorMessage,
        m_removePriority.lastError().text().isEmpty()
          ? QStringLiteral("Cleanup schedule row was not deleted exactly once.")
          : m_removePriority.lastError().text());
      m_removePriority.finish();
      return false;
    }
    m_removePriority.finish();
  }
  return true;
}

void CleanupScheduleIndex::setError(QString* target, QString message)
{
  if (target != nullptr)
  {
    *target = std::move(message);
  }
}

DeduplicateScheduleIndex::DeduplicateScheduleIndex(
  const QVector<qint64>& countsByScope,
  QVector<int> deviceSlotsByScope,
  const bool includeSequence)
#ifdef Q_OS_WIN
  : m_includeSequence(includeSequence)
#else
  : m_file(
      ownedSpoolTemplate(QLatin1StringView(kDeduplicateSchedulePrefix), QLatin1StringView("tmp")))
  , m_includeSequence(includeSequence)
#endif
  , m_deviceSlotsByScope(std::move(deviceSlotsByScope))
{
  m_sections.resize(countsByScope.size());
  qint64 baseRecord = 0;
  for (qsizetype scope = 0; scope < countsByScope.size(); ++scope)
  {
    Section& section = m_sections[scope];
    section.baseRecord = baseRecord;
    section.count = qMax<qint64>(0, countsByScope.at(scope));
    baseRecord += section.count;
  }
  m_totalRecords = baseRecord;
  const int deviceCount =
    m_deviceSlotsByScope.isEmpty()
      ? 0
      : (*std::max_element(m_deviceSlotsByScope.cbegin(), m_deviceSlotsByScope.cend()) + 1);
  m_scopesByDevice.resize(qMax(0, deviceCount));
  for (int scope = 0; scope < m_deviceSlotsByScope.size(); ++scope)
  {
    const int device = m_deviceSlotsByScope.at(scope);
    if (device >= 0 && device < m_scopesByDevice.size() && m_sections.at(scope).count > 0)
    {
      m_scopesByDevice[device].push_back(scope);
    }
  }
  m_nextScopeByDevice.resize(m_scopesByDevice.size());
}

bool DeduplicateScheduleIndex::open(
  const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
  const std::atomic_bool* cancellationToken,
  QString* errorMessage,
  const std::function<void()>& afterNamespaceLeaseForTesting,
  const std::function<void(qsizetype)>& observeNamespaceHandlesForTesting)
{
  if (m_totalRecords < 0 || m_totalRecords > kMaximumBytes / recordBytes())
  {
    setError(errorMessage, QStringLiteral("Deduplicate schedule exceeds its numeric bound."));
    return false;
  }
#ifdef Q_OS_WIN
  PrivateScanSpoolHandle privateFile;
  if (!privateFile.create(
        QLatin1StringView(kDeduplicateSchedulePrefix),
        QLatin1StringView("tmp"),
        GENERIC_READ | GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_RANDOM_ACCESS,
        0,
        handleBudget,
        cancellationToken,
        errorMessage,
        afterNamespaceLeaseForTesting,
        observeNamespaceHandlesForTesting))
  {
    return false;
  }
  m_filePath = privateFile.fileName();
  ReleasedPrivateScanSpoolHandle released = privateFile.release();
  const HANDLE nativeHandle = released.handle;
  const int descriptor =
    _open_osfhandle(reinterpret_cast<intptr_t>(nativeHandle), _O_BINARY | _O_NOINHERIT | _O_RDWR);
  if (descriptor < 0)
  {
    static_cast<void>(CloseHandle(nativeHandle));
    setError(
      errorMessage, QStringLiteral("Cannot bind the private Deduplicate schedule handle."));
    return false;
  }
  if (!m_file.open(descriptor, QIODevice::ReadWrite, QFileDevice::AutoCloseHandle))
  {
    static_cast<void>(_close(descriptor));
    setError(errorMessage, m_file.errorString());
    return false;
  }
  m_fileHandleReservation = std::move(released.reservation);
#else
  static_cast<void>(handleBudget);
  static_cast<void>(cancellationToken);
  static_cast<void>(afterNamespaceLeaseForTesting);
  static_cast<void>(observeNamespaceHandlesForTesting);
  if (!m_file.open())
  {
    setError(errorMessage, m_file.errorString());
    return false;
  }
  if (!m_file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner))
  {
    setError(errorMessage, QStringLiteral("Cannot restrict Deduplicate schedule access."));
    return false;
  }
#endif
  const qint64 bytes = m_totalRecords * recordBytes();
  if (!m_file.resize(bytes) || m_file.size() != bytes)
  {
    setError(errorMessage, QStringLiteral("Cannot allocate bounded Deduplicate schedule."));
    return false;
  }
  return true;
}

bool DeduplicateScheduleIndex::append(
  const int sourceScopeIndex,
  const qint64 spoolOffset,
  const qint64 sequence,
  QString* errorMessage,
  const bool requiresValidation)
{
  if (
    m_sealed || sourceScopeIndex < 0 || sourceScopeIndex >= m_sections.size() || spoolOffset < 0)
  {
    setError(errorMessage, QStringLiteral("Deduplicate schedule record is invalid."));
    return false;
  }
  Section& section = m_sections[sourceScopeIndex];
  if (section.written >= section.count)
  {
    setError(errorMessage, QStringLiteral("Deduplicate schedule section overflowed."));
    return false;
  }
  if (m_includeSequence && sequence < 0)
  {
    setError(errorMessage, QStringLiteral("Deduplicate schedule sequence is invalid."));
    return false;
  }
  const qint64 byteOffset = (section.baseRecord + section.written) * recordBytes();
  if (!m_file.seek(byteOffset))
  {
    setError(errorMessage, m_file.errorString());
    return false;
  }
  QDataStream output(&m_file);
  output.setByteOrder(QDataStream::LittleEndian);
  if (m_includeSequence)
  {
    output << sequence;
  }
  output << spoolOffset;
  output << static_cast<quint8>(requiresValidation ? 1 : 0);
  if (output.status() != QDataStream::Ok)
  {
    setError(errorMessage, m_file.errorString());
    return false;
  }
  ++section.written;
  ++m_recordsSinceFlush;
  if (m_recordsSinceFlush >= kFlushRecordInterval)
  {
    if (!m_file.flush())
    {
      setError(errorMessage, m_file.errorString());
      return false;
    }
    m_recordsSinceFlush = 0;
  }
  return true;
}

bool DeduplicateScheduleIndex::seal(const std::function<bool()>& cancellationRequested, QString* errorMessage)
{
  if (cancellationRequested && cancellationRequested())
  {
    return false;
  }
  for (const Section& section : std::as_const(m_sections))
  {
    if (section.written != section.count)
    {
      setError(errorMessage, QStringLiteral("Deduplicate schedule lost candidate offsets."));
      return false;
    }
  }
  if (!m_file.flush())
  {
    setError(errorMessage, m_file.errorString());
    return false;
  }
  if (cancellationRequested && cancellationRequested())
  {
    return false;
  }
  m_remainingRecords = m_totalRecords;
  m_sealed = true;
  return true;
}

bool DeduplicateScheduleIndex::takeNextBatch(
  const qsizetype maximumEntries,
  QVector<DeduplicateScheduleEntry>* entries,
  QString* errorMessage,
  const QVector<qsizetype>* deviceEntryLimits,
  BatchState* state)
{
  if (!m_sealed || entries == nullptr || maximumEntries <= 0)
  {
    setError(errorMessage, QStringLiteral("Deduplicate schedule replay is not ready."));
    return false;
  }
  if (
    deviceEntryLimits != nullptr
    && (deviceEntryLimits->size() != m_scopesByDevice.size() || state == nullptr))
  {
    setError(errorMessage, QStringLiteral("Deduplicate device quota shape is invalid."));
    return false;
  }
  if (state != nullptr)
  {
    *state = BatchState::Ready;
  }
  if (deviceEntryLimits != nullptr)
  {
    for (const qsizetype quota : std::as_const(*deviceEntryLimits))
    {
      if (quota < 0 || quota > maximumEntries)
      {
        setError(errorMessage, QStringLiteral("Deduplicate device quota is invalid."));
        return false;
      }
    }
  }
  entries->clear();
  entries->reserve(maximumEntries);
  QVector<qsizetype> deviceEntries;
  if (deviceEntryLimits != nullptr)
  {
    deviceEntries.fill(0, deviceEntryLimits->size());
  }
  bool madeProgress = true;
  while (entries->size() < maximumEntries && m_remainingRecords > 0 && madeProgress)
  {
    madeProgress = false;
    for (int device = 0; device < m_scopesByDevice.size() && entries->size() < maximumEntries;
         ++device)
    {
      const QVector<int>& scopes = m_scopesByDevice.at(device);
      for (qsizetype attempt = 0; attempt < scopes.size(); ++attempt)
      {
        const qsizetype position = (m_nextScopeByDevice[device] + attempt) % scopes.size();
        const int scope = scopes.at(position);
        Section& section = m_sections[scope];
        if (section.read >= section.count)
        {
          continue;
        }
        const qint64 byteOffset = (section.baseRecord + section.read) * recordBytes();

        bool requiresValidation = true;
        if (deviceEntryLimits != nullptr
            && deviceEntries.at(device) >= deviceEntryLimits->at(device))
        {
          // The validation flag is the final byte of the fixed-width
          // private record. Peek without advancing the section or the
          // sibling cursor so a regular head cannot be overtaken by a
          // later sibling on the same device.
          if (!m_file.seek(byteOffset + recordBytes() - 1))
          {
            setError(errorMessage, m_file.errorString());
            return false;
          }
          char flagByte = 0;
          if (!m_file.getChar(&flagByte))
          {
            setError(errorMessage, QStringLiteral("Deduplicate schedule flag is truncated."));
            return false;
          }
          const auto flag = static_cast<quint8>(static_cast<unsigned char>(flagByte));
          if (flag > 1)
          {
            setError(errorMessage, QStringLiteral("Deduplicate schedule flag is invalid."));
            return false;
          }
          requiresValidation = flag != 0;
          if (requiresValidation)
          {
            break;
          }
        }
        if (!m_file.seek(byteOffset))
        {
          setError(errorMessage, m_file.errorString());
          return false;
        }
        QDataStream input(&m_file);
        input.setByteOrder(QDataStream::LittleEndian);
        qint64 sequence = -1;
        qint64 spoolOffset = -1;
        if (m_includeSequence)
        {
          input >> sequence;
        }
        input >> spoolOffset;
        quint8 flag = 1;
        input >> flag;
        if (
          input.status() != QDataStream::Ok || spoolOffset < 0
          || (m_includeSequence && sequence < 0) || flag > 1)
        {
          setError(errorMessage, QStringLiteral("Deduplicate schedule contains invalid data."));
          return false;
        }
        requiresValidation = flag != 0;
        ++section.read;
        --m_remainingRecords;
        if (deviceEntryLimits != nullptr && requiresValidation)
        {
          ++deviceEntries[device];
        }
        m_nextScopeByDevice[device] = (position + 1) % scopes.size();
        entries->push_back(
          DeduplicateScheduleEntry{
            .sequence = sequence,
            .spoolOffset = spoolOffset,
            .sourceScopeIndex = scope,
            .deviceSlot = device,
          });
        madeProgress = true;
        break;
      }
    }
  }
  if (!entries->isEmpty())
  {
    if (state != nullptr)
    {
      *state = BatchState::Ready;
    }
    return true;
  }
  if (m_remainingRecords == 0)
  {
    if (state != nullptr)
    {
      *state = BatchState::Exhausted;
    }
    return true;
  }
  bool hasMappedRemainingRecords = false;
  for (const QVector<int>& scopes : std::as_const(m_scopesByDevice))
  {
    for (const int scope : scopes)
    {
      if (m_sections.at(scope).read < m_sections.at(scope).count)
      {
        hasMappedRemainingRecords = true;
        break;
      }
    }
    if (hasMappedRemainingRecords)
    {
      break;
    }
  }
  if (deviceEntryLimits != nullptr && hasMappedRemainingRecords)
  {
    if (state != nullptr)
    {
      *state = BatchState::WaitingForCredit;
    }
    return true;
  }
  if (m_remainingRecords != 0)
  {
    setError(errorMessage, QStringLiteral("Deduplicate schedule replay stalled."));
    return false;
  }
  return true;
}

bool DeduplicateScheduleIndex::hasRemainingEntriesForDevice(const qsizetype device) const noexcept
{
  if (device < 0 || device >= m_scopesByDevice.size())
  {
    return false;
  }
  for (const int scope : m_scopesByDevice.at(device))
  {
    const Section& section = m_sections.at(scope);
    if (section.read < section.count)
    {
      return true;
    }
  }
  return false;
}

void DeduplicateScheduleIndex::rewind() noexcept
{
  for (Section& section : m_sections)
  {
    section.read = 0;
  }
  m_remainingRecords = m_totalRecords;
}

QString DeduplicateScheduleIndex::fileName() const
{
#ifdef Q_OS_WIN
  return m_filePath;
#else
  return m_file.fileName();
#endif
}

qint64 DeduplicateScheduleIndex::recordBytes() const noexcept
{
  return static_cast<qint64>(sizeof(qint64)) * (m_includeSequence ? 2 : 1)
         + static_cast<qint64>(sizeof(quint8));
}

void DeduplicateScheduleIndex::setError(QString* target, const QString& message)
{
  if (target != nullptr)
  {
    *target = message;
  }
}

QByteArray binaryPhysicalIdentityKey(const dedup::PhysicalFileIdentity& identity)
{
  QByteArray key(kPhysicalIdentityKeyBytes, Qt::Uninitialized);
  for (int index = 0; index < static_cast<int>(sizeof(identity.volumeSerial)); ++index)
  {
    key[index] = static_cast<char>((identity.volumeSerial >> (index * 8)) & 0xFFU);
  }
  const QByteArray fileId = dedup::fileIdBytes(identity.fileId);
  if (
    fileId.size()
    != kPhysicalIdentityKeyBytes - static_cast<int>(sizeof(identity.volumeSerial)))
  {
    return {};
  }
  std::memcpy(
    key.data() + static_cast<qsizetype>(sizeof(identity.volumeSerial)),
    fileId.constData(),
    static_cast<std::size_t>(fileId.size()));
  return key;
}

PhysicalIdentitySpoolSet::PhysicalIdentitySpoolSet(
  const qint64 maximumRows,
  std::function<void()> afterNamespaceLeaseForTesting,
  std::function<void()> beforeDatabaseOpenForTesting)
  : m_afterNamespaceLeaseForTesting(std::move(afterNamespaceLeaseForTesting))
  , m_beforeDatabaseOpenForTesting(std::move(beforeDatabaseOpenForTesting))
#ifdef Q_OS_WIN
  , m_maximumRows(qBound<qint64>(1, maximumRows, kMaximumRows))
#else
  , m_file(
      ownedSpoolTemplate(QLatin1StringView(kIdentitySpoolPrefix), QLatin1StringView("sqlite")))
  , m_maximumRows(qBound<qint64>(1, maximumRows, kMaximumRows))
#endif
{
#ifndef Q_OS_WIN
  m_file.setAutoRemove(false);
#endif
}

PhysicalIdentitySpoolSet::~PhysicalIdentitySpoolSet()
{
  m_insertQuery = QSqlQuery();
  m_containsQuery = QSqlQuery();
  m_setCanonicalQuery = QSqlQuery();
  m_getCanonicalQuery = QSqlQuery();
  if (m_database.isValid())
  {
    if (m_database.isOpen())
    {
      m_database.rollback();
      m_database.close();
    }
    m_database = QSqlDatabase();
  }
  if (!m_connectionName.isEmpty())
  {
    QSqlDatabase::removeDatabase(m_connectionName);
  }
#ifdef Q_OS_WIN
  m_fileGuard.reset();
#else
  if (!m_databasePath.isEmpty())
  {
    static_cast<void>(QFile::remove(m_databasePath));
    static_cast<void>(QFile::remove(m_databasePath + QStringLiteral("-journal")));
    static_cast<void>(QFile::remove(m_databasePath + QStringLiteral("-wal")));
    static_cast<void>(QFile::remove(m_databasePath + QStringLiteral("-shm")));
  }
#endif
}

bool PhysicalIdentitySpoolSet::open(
  const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
  const std::atomic_bool* cancellationToken,
  QString* errorMessage,
  const std::function<void(qsizetype)>& observeNamespaceHandlesForTesting)
{
#ifdef Q_OS_WIN
  if (!m_fileGuard.create(
        QLatin1StringView(kIdentitySpoolPrefix),
        QLatin1StringView("sqlite"),
        GENERIC_READ | GENERIC_WRITE | FILE_READ_ATTRIBUTES | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        FILE_FLAG_RANDOM_ACCESS,
        1,
        handleBudget,
        cancellationToken,
        errorMessage,
        m_afterNamespaceLeaseForTesting,
        observeNamespaceHandlesForTesting))
  {
    return false;
  }
  m_databasePath = m_fileGuard.fileName();
#else
  static_cast<void>(handleBudget);
  static_cast<void>(cancellationToken);
  static_cast<void>(observeNamespaceHandlesForTesting);
  if (!m_file.open())
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot create physical-identity spool: %1").arg(m_file.errorString()));
    return false;
  }
  m_databasePath = m_file.fileName();
#endif

  m_connectionName =
    QStringLiteral("scan_identity_spool_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  m_database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
  m_database.setDatabaseName(m_databasePath);
  if (m_beforeDatabaseOpenForTesting)
  {
    m_beforeDatabaseOpenForTesting();
  }
  if (!m_database.open())
  {
#ifndef Q_OS_WIN
    m_file.close();
#endif
    setError(
      errorMessage,
      QStringLiteral("Cannot open physical-identity spool: %1")
        .arg(m_database.lastError().text()));
    return false;
  }
#ifndef Q_OS_WIN
  m_file.close();
#endif

  const QStringList setupStatements{
    QStringLiteral("PRAGMA page_size = 4096"),
    QStringLiteral("PRAGMA journal_mode = OFF"),
    QStringLiteral("PRAGMA synchronous = OFF"),
    QStringLiteral("PRAGMA temp_store = FILE"),
    QStringLiteral("PRAGMA mmap_size = 0"),
    QStringLiteral("PRAGMA cache_size = -2048"),
    QStringLiteral("PRAGMA max_page_count = %1").arg(kMaximumPageCount),
  };
  for (const QString& statement : setupStatements)
  {
    QSqlQuery setup(m_database);
    if (!setup.exec(statement))
    {
      setError(
        errorMessage,
        QStringLiteral("Cannot configure physical-identity spool: %1")
          .arg(setup.lastError().text()));
      return false;
    }
  }

  QSqlQuery createTable(m_database);
  const QString strictTableSql = QStringLiteral(
    "CREATE TABLE seen_physical_identity ("
    "identity BLOB NOT NULL PRIMARY KEY "
    "CHECK(typeof(identity) = 'blob' AND length(identity) = 24), "
    "canonical_sequence INTEGER NOT NULL DEFAULT -1 CHECK(canonical_sequence >= -1)"
    ") STRICT, WITHOUT ROWID");
  if (!createTable.exec(strictTableSql))
  {
    // SQLite before 3.37 has no STRICT tables. The explicit storage-class
    // constraint remains mandatory on that compatibility path.
    const QString compatibleTableSql = QStringLiteral(
      "CREATE TABLE seen_physical_identity ("
      "identity BLOB NOT NULL PRIMARY KEY "
      "CHECK(typeof(identity) = 'blob' AND length(identity) = 24), "
      "canonical_sequence INTEGER NOT NULL DEFAULT -1 CHECK(canonical_sequence >= -1)"
      ") WITHOUT ROWID");
    if (!createTable.exec(compatibleTableSql))
    {
      setError(
        errorMessage,
        QStringLiteral("Cannot create the exact physical-identity spool: %1")
          .arg(createTable.lastError().text()));
      return false;
    }
  }

  const auto verifyPragma =
    [&](const QString& pragma, const qint64 expected, qint64* effectiveValue) {
      QSqlQuery query(m_database);
      if (!query.exec(QStringLiteral("PRAGMA %1").arg(pragma)) || !query.next())
      {
        setError(
          errorMessage,
          QStringLiteral("Cannot verify physical-identity spool %1: %2")
            .arg(pragma, query.lastError().text()));
        return false;
      }
      const qint64 actual = query.value(0).toLongLong();
      if (effectiveValue != nullptr)
      {
        *effectiveValue = actual;
      }
      if (actual != expected)
      {
        setError(
          errorMessage,
          QStringLiteral("Physical-identity spool %1 is %2; expected %3.")
            .arg(pragma)
            .arg(actual)
            .arg(expected));
        return false;
      }
      return true;
    };
  if (
    !verifyPragma(QStringLiteral("page_size"), kPageSize, &m_effectivePageSize)
    || !verifyPragma(
      QStringLiteral("max_page_count"), kMaximumPageCount, &m_effectiveMaxPageCount))
  {
    return false;
  }
  if (!m_database.transaction())
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot start physical-identity spool: %1")
        .arg(m_database.lastError().text()));
    return false;
  }

  m_insertQuery = QSqlQuery(m_database);
  m_containsQuery = QSqlQuery(m_database);
  m_setCanonicalQuery = QSqlQuery(m_database);
  m_getCanonicalQuery = QSqlQuery(m_database);
  if (
    !m_insertQuery.prepare(
      QStringLiteral("INSERT OR IGNORE INTO seen_physical_identity(identity) VALUES(?)"))
    || !m_containsQuery.prepare(
      QStringLiteral("SELECT 1 FROM seen_physical_identity WHERE identity = ?"))
    || !m_setCanonicalQuery.prepare(QStringLiteral(
      "UPDATE seen_physical_identity SET canonical_sequence = ? WHERE identity = ?"))
    || !m_getCanonicalQuery.prepare(
      QStringLiteral("SELECT canonical_sequence FROM seen_physical_identity WHERE identity = ?")))
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot prepare physical-identity spool queries: %1")
        .arg(m_database.lastError().text()));
    return false;
  }
  return true;
}

PhysicalIdentityInsertResult
  PhysicalIdentitySpoolSet::insert(const dedup::PhysicalFileIdentity& identity, QString* errorMessage)
{
  const QByteArray key = binaryPhysicalIdentityKey(identity);
  if (key.size() != kPhysicalIdentityKeyBytes)
  {
    setError(errorMessage, QStringLiteral("Cannot encode a physical identity for scan replay."));
    return PhysicalIdentityInsertResult::Error;
  }

  if (m_rowCount >= m_maximumRows)
  {
    m_containsQuery.bindValue(0, key);
    if (!m_containsQuery.exec())
    {
      setError(
        errorMessage,
        QStringLiteral("Cannot query the physical-identity spool: %1")
          .arg(m_containsQuery.lastError().text()));
      m_containsQuery.finish();
      return PhysicalIdentityInsertResult::Error;
    }
    const bool alreadyPresent = m_containsQuery.next();
    m_containsQuery.finish();
    if (alreadyPresent)
    {
      return PhysicalIdentityInsertResult::AlreadyPresent;
    }
    setError(
      errorMessage,
      QStringLiteral("Scan physical-identity spool reached its %1-entry safety limit.")
        .arg(m_maximumRows));
    return PhysicalIdentityInsertResult::Error;
  }

  m_insertQuery.bindValue(0, key);
  if (!m_insertQuery.exec())
  {
    setError(
      errorMessage,
      QStringLiteral("Cannot extend the bounded physical-identity spool (%1 MiB maximum): %2")
        .arg(kMaximumDatabaseBytes / (1024LL * 1024LL))
        .arg(m_insertQuery.lastError().text()));
    m_insertQuery.finish();
    return PhysicalIdentityInsertResult::Error;
  }
  const qint64 affectedRows = m_insertQuery.numRowsAffected();
  m_insertQuery.finish();
  if (affectedRows == 0)
  {
    return PhysicalIdentityInsertResult::AlreadyPresent;
  }
  if (affectedRows != 1)
  {
    setError(
      errorMessage, QStringLiteral("Physical-identity spool returned an invalid row count."));
    return PhysicalIdentityInsertResult::Error;
  }
  ++m_rowCount;
  return PhysicalIdentityInsertResult::Inserted;
}

bool PhysicalIdentitySpoolSet::canonicalSequence(
  const dedup::PhysicalFileIdentity& identity,
  const qint64 candidateSequence,
  qint64* canonicalSequence,
  QString* errorMessage)
{
  if (candidateSequence < 0 || canonicalSequence == nullptr)
  {
    setError(errorMessage, QStringLiteral("Physical-identity sequence is invalid."));
    return false;
  }
  const QByteArray key = binaryPhysicalIdentityKey(identity);
  const PhysicalIdentityInsertResult inserted = insert(identity, errorMessage);
  if (inserted == PhysicalIdentityInsertResult::Error)
  {
    return false;
  }
  if (inserted == PhysicalIdentityInsertResult::Inserted)
  {
    m_setCanonicalQuery.bindValue(0, candidateSequence);
    m_setCanonicalQuery.bindValue(1, key);
    if (!m_setCanonicalQuery.exec() || m_setCanonicalQuery.numRowsAffected() != 1)
    {
      setError(errorMessage, m_setCanonicalQuery.lastError().text());
      m_setCanonicalQuery.finish();
      return false;
    }
    m_setCanonicalQuery.finish();
    *canonicalSequence = candidateSequence;
    return true;
  }

  m_getCanonicalQuery.bindValue(0, key);
  if (!m_getCanonicalQuery.exec() || !m_getCanonicalQuery.next())
  {
    setError(errorMessage, m_getCanonicalQuery.lastError().text());
    m_getCanonicalQuery.finish();
    return false;
  }
  *canonicalSequence = m_getCanonicalQuery.value(0).toLongLong();
  m_getCanonicalQuery.finish();
  if (*canonicalSequence < 0)
  {
    setError(errorMessage, QStringLiteral("Physical-identity canonical sequence is invalid."));
    return false;
  }
  return true;
}

qint64 PhysicalIdentitySpoolSet::rowCount() const noexcept
{
  return m_rowCount;
}

qint64 PhysicalIdentitySpoolSet::databaseBytes() const
{
  return QFileInfo(m_databasePath).size();
}

QString PhysicalIdentitySpoolSet::databasePath() const
{
  return m_databasePath;
}

qint64 PhysicalIdentitySpoolSet::effectivePageSize() const noexcept
{
  return m_effectivePageSize;
}

qint64 PhysicalIdentitySpoolSet::effectiveMaxPageCount() const noexcept
{
  return m_effectiveMaxPageCount;
}

void PhysicalIdentitySpoolSet::setError(QString* target, QString message)
{
  if (target != nullptr)
  {
    *target = std::move(message);
  }
}

}  // namespace scan_internal
