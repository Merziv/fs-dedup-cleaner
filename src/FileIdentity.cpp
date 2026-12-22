#include "FileIdentity.h"

#include "WindowsLocator.h"

#include <QtCore/QString>
#include <QtCore/QStringView>
#include <algorithm>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#include <Windows.h>
#include <winternl.h>
#endif

namespace dedup {

namespace {

[[nodiscard]] constexpr bool
  isValidNativeHandleValue(const NativeFileHandle::native_handle_type value) noexcept
{
  return value != NativeFileHandle::invalidNativeHandle()
         && value != std::numeric_limits<NativeFileHandle::native_handle_type>::max();
}

#ifdef _WIN32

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
using NtSetInformationFileFunction =
  NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);

struct NativeApi
{
  NtCreateFileFunction createFile{};
  NtSetInformationFileFunction setInformationFile{};
  RtlNtStatusToDosErrorFunction statusToDosError{};
};

struct NormalizedPath
{
  std::wstring absoluteDosPath;
  std::wstring rootDosPath;
  std::vector<std::wstring> components;
  bool requireDirectory{};
};

struct AttributeSnapshot
{
  FileAttributes attributes{};
  ReparseTag tag{kNoReparseTag};
  PhysicalFileIdentity::Source source{PhysicalFileIdentity::Source::ExtendedFileId};
  LegacyFileInformation legacyInformation;

  [[nodiscard]] bool operator==(const AttributeSnapshot&) const noexcept = default;
};

struct OpenedAnchoredPath
{
  std::vector<NativeFileHandle> ancestors;
  NativeFileHandle target;
  AttributeSnapshot attributes;
  std::filesystem::path normalizedInputPath;
};

struct RequiredMetadata
{
  FILE_ID_INFO fileId{};
  FILE_BASIC_INFO basic{};
  FILE_STANDARD_INFO standard{};
  AttributeSnapshot attributes;
};

[[nodiscard]] std::expected<FinalNormalizedPath, FileIdentityError> queryFinalPath(
  const NativeFileHandle& handle,
  const std::filesystem::path& path,
  std::optional<ReparseTag> reparseTag = std::nullopt);
[[nodiscard]] std::expected<RequiredMetadata, FileIdentityError> queryRequiredMetadata(
  const NativeFileHandle& handle,
  const std::filesystem::path& path,
  const FileInspectionPolicy& policy = {});
[[nodiscard]] PhysicalFileIdentity
  identityFromMetadata(const RequiredMetadata& metadata, FinalNormalizedPath finalPath);

struct CaseSensitiveDirectoryInfo
{
  ULONG flags{};
};

constexpr FILE_INFO_BY_HANDLE_CLASS kFileCaseSensitiveInfo =
  static_cast<FILE_INFO_BY_HANDLE_CLASS>(23);
constexpr ULONG kCaseSensitiveDirectoryFlag = 0x00000001U;

[[nodiscard]] HANDLE windowsHandle(const NativeFileHandle& handle) noexcept
{
  return reinterpret_cast<HANDLE>(handle.get());
}

[[nodiscard]] NativeFileHandle::native_handle_type nativeHandleValue(const HANDLE handle) noexcept
{
  return reinterpret_cast<NativeFileHandle::native_handle_type>(handle);
}

[[nodiscard]] FileIdentityError makeError(
  const FileIdentityErrorCode code,
  const FileIdentityOperation operation,
  const std::filesystem::path& path,
  const NativeErrorDomain nativeErrorDomain = NativeErrorDomain::None,
  const std::uint32_t nativeError = 0U,
  const std::optional<ReparseTag> reparseTag = std::nullopt)
{
  return FileIdentityError{code, operation, nativeErrorDomain, nativeError, path, reparseTag};
}

[[nodiscard]] bool isNotFoundError(const std::uint32_t error) noexcept
{
  return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
         || error == ERROR_INVALID_NAME || error == ERROR_BAD_NETPATH
         || error == ERROR_BAD_NET_NAME;
}

[[nodiscard]] FileIdentityError openError(
  const FileIdentityOperation operation,
  const std::filesystem::path& path,
  const NativeErrorDomain domain,
  const std::uint32_t error)
{
  return makeError(
    domain == NativeErrorDomain::Win32 && isNotFoundError(error)
      ? FileIdentityErrorCode::PathNotFound
      : FileIdentityErrorCode::OpenFailed,
    operation,
    path,
    domain,
    error);
}

[[nodiscard]] wchar_t asciiUpper(const wchar_t character) noexcept
{
  if (character >= L'a' && character <= L'z')
  {
    return static_cast<wchar_t>(character - (L'a' - L'A'));
  }
  return character;
}

[[nodiscard]] bool
  startsWithAsciiInsensitive(const std::wstring_view value, const std::wstring_view prefix) noexcept
{
  if (value.size() < prefix.size())
  {
    return false;
  }
  for (std::size_t index = 0; index < prefix.size(); ++index)
  {
    if (asciiUpper(value[index]) != asciiUpper(prefix[index]))
    {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool isDriveRootedPath(const std::wstring_view path) noexcept
{
  return path.size() >= 3U
         && ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z'))
         && path[1] == L':' && path[2] == L'\\';
}

[[nodiscard]] bool hasUnsupportedComponentSyntax(const std::wstring_view component)
{
  const QString text =
    QString::fromWCharArray(component.data(), static_cast<qsizetype>(component.size()));
  return !validateWindowsPathComponent(QStringView(text));
}

[[nodiscard]] std::expected<NormalizedPath, FileIdentityError>
  normalizePath(const std::filesystem::path& requestedPath)
{
  if (requestedPath.empty())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::InvalidPath, FileIdentityOperation::NormalizePath, requestedPath));
  }

  const std::wstring requestedNative = requestedPath.native();
  const QString locatorText =
    QString::fromWCharArray(requestedNative.data(), static_cast<qsizetype>(requestedNative.size()));
  const auto parsedLocator = parseWindowsAbsoluteLocator(QStringView(locatorText));
  if (!parsedLocator)
  {
    return std::unexpected(makeError(
      parsedLocator.error().code == PathSyntaxError::Code::Empty
        ? FileIdentityErrorCode::InvalidPath
        : FileIdentityErrorCode::UnsupportedPathSyntax,
      FileIdentityOperation::NormalizePath,
      requestedPath));
  }
  const bool requestedTrailingSeparator =
    !requestedNative.empty() && (requestedNative.back() == L'\\' || requestedNative.back() == L'/');
  std::wstring input = parsedLocator->nativeText().toStdWString();
  std::ranges::replace(input, L'/', L'\\');

  constexpr std::wstring_view kExtendedUncPrefix = L"\\\\?\\UNC\\";
  constexpr std::wstring_view kExtendedPrefix = L"\\\\?\\";
  constexpr std::wstring_view kDevicePrefix = L"\\\\.\\";

  if (startsWithAsciiInsensitive(input, kExtendedUncPrefix))
  {
    input = L"\\\\" + input.substr(kExtendedUncPrefix.size());
  }
  else if (startsWithAsciiInsensitive(input, kExtendedPrefix))
  {
    const std::wstring_view suffix(
      input.data() + kExtendedPrefix.size(), input.size() - kExtendedPrefix.size());
    if (!isDriveRootedPath(suffix))
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::UnsupportedPathSyntax,
        FileIdentityOperation::NormalizePath,
        requestedPath));
    }
    input.erase(0U, kExtendedPrefix.size());
  }
  else if (startsWithAsciiInsensitive(input, kDevicePrefix))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnsupportedPathSyntax,
      FileIdentityOperation::NormalizePath,
      requestedPath));
  }

  DWORD capacity = GetFullPathNameW(input.c_str(), 0U, nullptr, nullptr);
  if (capacity == 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::InvalidPath,
      FileIdentityOperation::NormalizePath,
      requestedPath,
      NativeErrorDomain::Win32,
      GetLastError()));
  }

  std::wstring fullPath;
  for (unsigned int attempt = 0U; attempt < 3U; ++attempt)
  {
    std::vector<wchar_t> buffer(capacity);
    const DWORD written = GetFullPathNameW(input.c_str(), capacity, buffer.data(), nullptr);
    if (written == 0U)
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::NormalizePath,
        requestedPath,
        NativeErrorDomain::Win32,
        GetLastError()));
    }
    if (written < capacity)
    {
      fullPath.assign(buffer.data(), written);
      break;
    }
    if (written == std::numeric_limits<DWORD>::max())
    {
      break;
    }
    capacity = written + 1U;
  }
  if (fullPath.empty())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::InvalidPath, FileIdentityOperation::NormalizePath, requestedPath));
  }

  std::ranges::replace(fullPath, L'/', L'\\');
  const bool hadTrailingSeparator = requestedTrailingSeparator || fullPath.back() == L'\\';

  std::wstring rootPath;
  std::size_t componentOffset{};
  if (isDriveRootedPath(fullPath))
  {
    rootPath = fullPath.substr(0U, 3U);
    componentOffset = 3U;
  }
  else if (fullPath.starts_with(L"\\\\"))
  {
    const std::size_t serverEnd = fullPath.find(L'\\', 2U);
    if (serverEnd == std::wstring::npos || serverEnd == 2U)
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::UnsupportedPathSyntax,
        FileIdentityOperation::NormalizePath,
        requestedPath));
    }
    const std::size_t shareStart = serverEnd + 1U;
    const std::size_t shareEnd = fullPath.find(L'\\', shareStart);
    if (shareStart >= fullPath.size() || shareEnd == shareStart)
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::UnsupportedPathSyntax,
        FileIdentityOperation::NormalizePath,
        requestedPath));
    }
    if (shareEnd == std::wstring::npos)
    {
      rootPath = fullPath + L'\\';
      componentOffset = fullPath.size();
    }
    else
    {
      rootPath = fullPath.substr(0U, shareEnd + 1U);
      componentOffset = shareEnd + 1U;
    }
  }
  else
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnsupportedPathSyntax,
      FileIdentityOperation::NormalizePath,
      requestedPath));
  }

  std::vector<std::wstring> components;
  while (componentOffset < fullPath.size())
  {
    while (componentOffset < fullPath.size() && fullPath[componentOffset] == L'\\')
    {
      ++componentOffset;
    }
    if (componentOffset == fullPath.size())
    {
      break;
    }
    const std::size_t componentEnd = fullPath.find(L'\\', componentOffset);
    const std::size_t length = componentEnd == std::wstring::npos
                                 ? fullPath.size() - componentOffset
                                 : componentEnd - componentOffset;
    std::wstring component = fullPath.substr(componentOffset, length);
    if (
      hasUnsupportedComponentSyntax(component)
      || component.size() > std::numeric_limits<USHORT>::max() / sizeof(wchar_t))
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::UnsupportedPathSyntax,
        FileIdentityOperation::NormalizePath,
        requestedPath));
    }
    components.push_back(std::move(component));
    if (componentEnd == std::wstring::npos)
    {
      break;
    }
    componentOffset = componentEnd + 1U;
  }

  std::wstring absolutePath = rootPath;
  for (const std::wstring& component : components)
  {
    if (absolutePath.back() != L'\\')
    {
      absolutePath += L'\\';
    }
    absolutePath += component;
  }

  // Read before the move below: a braced list evaluates left to right.
  const bool requireDirectory = hadTrailingSeparator && !components.empty();
  return NormalizedPath{
    std::move(absolutePath), std::move(rootPath), std::move(components), requireDirectory};
}

[[nodiscard]] std::wstring extendedRootPath(const std::wstring_view rootPath)
{
  if (rootPath.starts_with(L"\\\\"))
  {
    return L"\\\\?\\UNC\\" + std::wstring(rootPath.substr(2U));
  }
  return L"\\\\?\\" + std::wstring(rootPath);
}

[[nodiscard]] const NativeApi& nativeApi() noexcept
{
  static const NativeApi api = [] {
    NativeApi loaded;
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll != nullptr)
    {
      loaded.createFile =
        reinterpret_cast<NtCreateFileFunction>(GetProcAddress(ntdll, "NtCreateFile"));
      loaded.setInformationFile = reinterpret_cast<NtSetInformationFileFunction>(
        GetProcAddress(ntdll, "NtSetInformationFile"));
      loaded.statusToDosError = reinterpret_cast<RtlNtStatusToDosErrorFunction>(
        GetProcAddress(ntdll, "RtlNtStatusToDosError"));
    }
    return loaded;
  }();
  return api;
}

template<typename Info>
[[nodiscard]] std::expected<Info, FileIdentityError> queryHandleInfo(
  const NativeFileHandle& handle,
  const FILE_INFO_BY_HANDLE_CLASS informationClass,
  const FileIdentityOperation operation,
  const std::filesystem::path& path,
  const FileInspectionPolicy& policy = {})
{
  static_assert(sizeof(Info) <= std::numeric_limits<DWORD>::max());
  if (policy.informationClassErrorOverride)
  {
    const std::optional<std::uint32_t> forcedError =
      policy.informationClassErrorOverride(handle.get(), operation);
    if (forcedError && *forcedError != ERROR_SUCCESS)
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::MetadataQueryFailed,
        operation,
        path,
        NativeErrorDomain::Win32,
        *forcedError));
    }
  }
  Info info{};
  if (!GetFileInformationByHandleEx(
        windowsHandle(handle), informationClass, &info, static_cast<DWORD>(sizeof(info))))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::MetadataQueryFailed,
      operation,
      path,
      NativeErrorDomain::Win32,
      GetLastError()));
  }
  return info;
}

[[nodiscard]] bool isInformationClassUnsupported(const std::uint32_t error) noexcept
{
  return error == ERROR_INVALID_FUNCTION || error == ERROR_INVALID_PARAMETER
         || error == ERROR_NOT_SUPPORTED || error == ERROR_CALL_NOT_IMPLEMENTED
         || error == ERROR_INVALID_LEVEL;
}

[[nodiscard]] bool queryVolumeSupportsReparsePoints(
  const NativeFileHandle& handle,
  const FileInspectionPolicy& policy,
  bool& supported,
  std::uint32_t& error)
{
  if (policy.volumeSupportsReparsePointsQueryOverride)
  {
    return policy.volumeSupportsReparsePointsQueryOverride(handle.get(), supported, error);
  }
  DWORD fileSystemFlags = 0U;
  if (!GetVolumeInformationByHandleW(
        windowsHandle(handle), nullptr, 0U, nullptr, nullptr, &fileSystemFlags, nullptr, 0U))
  {
    error = GetLastError();
    return false;
  }
  supported = (fileSystemFlags & FILE_SUPPORTS_REPARSE_POINTS) != 0U;
  error = ERROR_SUCCESS;
  return true;
}

[[nodiscard]] bool queryLegacyFileInformation(
  const NativeFileHandle& handle,
  const FileInspectionPolicy& policy,
  LegacyFileInformation& result,
  std::uint32_t& error)
{
  if (policy.legacyFileInformationQueryOverride)
  {
    return policy.legacyFileInformationQueryOverride(handle.get(), result, error);
  }
  BY_HANDLE_FILE_INFORMATION information{};
  if (!GetFileInformationByHandle(windowsHandle(handle), &information))
  {
    error = GetLastError();
    return false;
  }
  result.attributes = static_cast<FileAttributes>(information.dwFileAttributes);
  result.volumeSerial = static_cast<VolumeSerial>(information.dwVolumeSerialNumber);
  result.fileId = (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32U)
                  | static_cast<std::uint64_t>(information.nFileIndexLow);
  error = ERROR_SUCCESS;
  return true;
}

[[nodiscard]] std::expected<LegacyFileInformation, FileIdentityError> legacyFileInformationFallback(
  const NativeFileHandle& handle,
  const std::filesystem::path& path,
  const FileIdentityOperation operation,
  const FileIdentityError& informationClassError,
  const FileInspectionPolicy& policy)
{
  if (
    informationClassError.nativeErrorDomain != NativeErrorDomain::Win32
    || !isInformationClassUnsupported(informationClassError.nativeError))
  {
    return std::unexpected(informationClassError);
  }

  bool supportsReparsePoints = true;
  std::uint32_t proofError = ERROR_SUCCESS;
  if (!queryVolumeSupportsReparsePoints(handle, policy, supportsReparsePoints, proofError))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::MetadataQueryFailed,
      operation,
      path,
      NativeErrorDomain::Win32,
      proofError));
  }
  if (supportsReparsePoints)
  {
    return std::unexpected(informationClassError);
  }

  LegacyFileInformation legacy;
  std::uint32_t legacyError = ERROR_SUCCESS;
  if (!queryLegacyFileInformation(handle, policy, legacy, legacyError))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::MetadataQueryFailed,
      operation,
      path,
      NativeErrorDomain::Win32,
      legacyError));
  }
  if (isReparsePoint(legacy.attributes))
  {
    return std::unexpected(
      makeError(FileIdentityErrorCode::PathChangedDuringInspection, operation, path));
  }
  return legacy;
}

[[nodiscard]] std::expected<AttributeSnapshot, FileIdentityError> queryAttributes(
  const NativeFileHandle& handle,
  const std::filesystem::path& path,
  const FileInspectionPolicy& policy = {})
{
  const auto native = queryHandleInfo<FILE_ATTRIBUTE_TAG_INFO>(
    handle, FileAttributeTagInfo, FileIdentityOperation::QueryAttributesAndTag, path, policy);
  if (!native)
  {
    auto legacy = legacyFileInformationFallback(
      handle, path, FileIdentityOperation::QueryAttributesAndTag, native.error(), policy);
    if (!legacy)
    {
      return std::unexpected(legacy.error());
    }
    return AttributeSnapshot{
      legacy->attributes, kNoReparseTag, PhysicalFileIdentity::Source::LegacyFileIndex, *legacy};
  }

  const FileAttributes attributes = static_cast<FileAttributes>(native->FileAttributes);
  const ReparseTag tag = static_cast<ReparseTag>(native->ReparseTag);
  if (isReparsePoint(attributes) != (tag != kNoReparseTag))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::QueryAttributesAndTag,
      path,
      NativeErrorDomain::None,
      0U,
      tag));
  }
  return AttributeSnapshot{attributes, tag};
}

[[nodiscard]] std::expected<NativeFileHandle, FileIdentityError> openRoot(
  const NormalizedPath& path,
  const DWORD desiredAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE,
  const DWORD shareAccess = FILE_SHARE_READ)
{
  const std::wstring nativePath = extendedRootPath(path.rootDosPath);
  const HANDLE rawHandle = CreateFileW(
    nativePath.c_str(),
    desiredAccess,
    shareAccess,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
    nullptr);
  if (rawHandle == INVALID_HANDLE_VALUE)
  {
    const std::uint32_t error = GetLastError();
    return std::unexpected(openError(
      FileIdentityOperation::OpenRoot,
      std::filesystem::path(path.rootDosPath),
      NativeErrorDomain::Win32,
      error));
  }
  return NativeFileHandle(nativeHandleValue(rawHandle));
}

[[nodiscard]] bool queryVolumeCaseSensitiveLookup(
  const NativeFileHandle& directory,
  const FileInspectionPolicy& policy,
  bool& supported,
  std::uint32_t& error)
{
  if (policy.volumeCaseSensitiveLookupQueryOverride)
  {
    return policy.volumeCaseSensitiveLookupQueryOverride(directory.get(), supported, error);
  }

  DWORD fileSystemFlags = 0U;
  if (!GetVolumeInformationByHandleW(
        windowsHandle(directory), nullptr, 0U, nullptr, nullptr, &fileSystemFlags, nullptr, 0U))
  {
    error = GetLastError();
    return false;
  }
  supported = (fileSystemFlags & FILE_CASE_SENSITIVE_SEARCH) != 0U;
  error = ERROR_SUCCESS;
  return true;
}

[[nodiscard]] bool queryDirectoryCaseSensitivity(
  const NativeFileHandle& directory,
  const FileInspectionPolicy& policy,
  bool& enabled,
  std::uint32_t& error)
{
  CaseSensitiveDirectoryInfo information{};
  const bool queried =
    policy.caseSensitivityQueryOverride
      ? policy.caseSensitivityQueryOverride(directory.get(), enabled, error)
      : GetFileInformationByHandleEx(
          windowsHandle(directory), kFileCaseSensitiveInfo, &information, sizeof(information))
          != FALSE;
  if (queried)
  {
    if (!policy.caseSensitivityQueryOverride)
    {
      enabled = (information.flags & kCaseSensitiveDirectoryFlag) != 0U;
    }
    error = ERROR_SUCCESS;
    return true;
  }
  if (!policy.caseSensitivityQueryOverride)
  {
    error = GetLastError();
  }
  if (!isInformationClassUnsupported(error))
  {
    return false;
  }

  const std::uint32_t informationError = error;
  bool volumeSupportsCaseSensitiveLookup = false;
  if (!queryVolumeCaseSensitiveLookup(directory, policy, volumeSupportsCaseSensitiveLookup, error))
  {
    return false;
  }
  if (volumeSupportsCaseSensitiveLookup)
  {
    error = informationError;
    return false;
  }
  enabled = false;
  error = ERROR_SUCCESS;
  return true;
}

[[nodiscard]] std::expected<NativeFileHandle, FileIdentityError> openChild(
  const NativeFileHandle& parent,
  const std::wstring& childName,
  const std::filesystem::path& childPath,
  const ACCESS_MASK desiredAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE,
  const ULONG shareAccess = FILE_SHARE_READ,
  const FileInspectionPolicy& policy = {},
  const bool sequentialContentAccess = false,
  const ULONG createDisposition = FILE_OPEN)
{
  const NativeApi& api = nativeApi();
  if (api.createFile == nullptr)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::NativeApiUnavailable,
      FileIdentityOperation::LoadNativeApi,
      childPath));
  }

  UNICODE_STRING name{};
  name.Length = static_cast<USHORT>(childName.size() * sizeof(wchar_t));
  name.MaximumLength = name.Length;
  name.Buffer = const_cast<PWSTR>(childName.data());

  OBJECT_ATTRIBUTES attributes{};
  attributes.Length = sizeof(attributes);
  attributes.RootDirectory = windowsHandle(parent);
  attributes.ObjectName = &name;
  bool caseSensitive = false;
  std::uint32_t caseSensitivityError = ERROR_SUCCESS;
  if (!queryDirectoryCaseSensitivity(parent, policy, caseSensitive, caseSensitivityError))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::MetadataQueryFailed,
      FileIdentityOperation::QueryAttributesAndTag,
      childPath,
      NativeErrorDomain::Win32,
      caseSensitivityError));
  }
  attributes.Attributes = caseSensitive ? 0U : OBJ_CASE_INSENSITIVE;

  IO_STATUS_BLOCK ioStatus{};
  HANDLE rawHandle{};
  ULONG createOptions =
    FILE_OPEN_REPARSE_POINT | FILE_OPEN_FOR_BACKUP_INTENT | FILE_SYNCHRONOUS_IO_NONALERT;
  if (sequentialContentAccess)
  {
    // This is a cache-manager hint only. It is applied exclusively to the final, handle-bound
    // content object used by hashing; namespace traversal and mutation handles remain unchanged.
    createOptions |= FILE_SEQUENTIAL_ONLY;
  }
  const NTSTATUS status = api.createFile(
    &rawHandle,
    desiredAccess,
    &attributes,
    &ioStatus,
    nullptr,
    0U,
    shareAccess,
    createDisposition,
    createOptions,
    nullptr,
    0U);
  if (status < 0)
  {
    if (rawHandle != nullptr && rawHandle != INVALID_HANDLE_VALUE)
    {
      CloseHandle(rawHandle);
    }
    if (api.statusToDosError != nullptr)
    {
      const std::uint32_t error = api.statusToDosError(status);
      return std::unexpected(openError(
        FileIdentityOperation::OpenComponent, childPath, NativeErrorDomain::Win32, error));
    }
    return std::unexpected(openError(
      FileIdentityOperation::OpenComponent,
      childPath,
      NativeErrorDomain::NtStatus,
      static_cast<std::uint32_t>(status)));
  }
  if (rawHandle == nullptr || rawHandle == INVALID_HANDLE_VALUE)
  {
    return std::unexpected(openError(
      FileIdentityOperation::OpenComponent,
      childPath,
      NativeErrorDomain::NtStatus,
      static_cast<std::uint32_t>(status)));
  }
  return NativeFileHandle(nativeHandleValue(rawHandle));
}

[[nodiscard]] std::expected<NativeFileHandle, FileIdentityError> duplicateHandle(
  const NativeFileHandle& source,
  const std::filesystem::path& path,
  const FileIdentityOperation operation)
{
  if (!source.valid())
  {
    return std::unexpected(makeError(FileIdentityErrorCode::OpenFailed, operation, path));
  }
  HANDLE duplicate = INVALID_HANDLE_VALUE;
  if (!DuplicateHandle(
        GetCurrentProcess(),
        windowsHandle(source),
        GetCurrentProcess(),
        &duplicate,
        0U,
        FALSE,
        DUPLICATE_SAME_ACCESS))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::OpenFailed,
      operation,
      path,
      NativeErrorDomain::Win32,
      GetLastError()));
  }
  return NativeFileHandle(nativeHandleValue(duplicate));
}

[[nodiscard]] std::expected<OpenedAnchoredPath, FileIdentityError> openAnchoredPath(
  const std::filesystem::path& requestedPath,
  const ACCESS_MASK finalDesiredAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE,
  const ULONG finalShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
  const FileInspectionPolicy& policy = {},
  const ULONG ancestorShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE,
  const std::size_t maximumHandles = std::numeric_limits<std::size_t>::max(),
  const FileContentLeaseMode leaseMode = FileContentLeaseMode::SharedRead)
{
  auto normalized = normalizePath(requestedPath);
  if (!normalized)
  {
    return std::unexpected(normalized.error());
  }
  if (maximumHandles == 0U || normalized->components.size() >= maximumHandles)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnsupportedPathSyntax,
      FileIdentityOperation::NormalizePath,
      requestedPath));
  }

  const bool rootIsFinal = normalized->components.empty();
  ACCESS_MASK effectiveFinalDesiredAccess = finalDesiredAccess;
  ULONG effectiveFinalShareAccess = finalShareAccess;
  if (leaseMode != FileContentLeaseMode::SharedRead)
  {
    effectiveFinalDesiredAccess |= FILE_READ_DATA;
  }
  // A delete-exclusive lease is also used while SQLite has the leaf open by
  // path (fresh-schema creation, validation, and the exFAT probe).  Retain
  // write access on that handle so the service can flush the same object
  // without reopening an unbound locator after the SQL connection closes.
  if (leaseMode == FileContentLeaseMode::NoDeleteSharing)
  {
    effectiveFinalDesiredAccess |= FILE_WRITE_DATA;
  }
  if (
    leaseMode == FileContentLeaseMode::NoWriteSharing
    || leaseMode == FileContentLeaseMode::NoWriteOrDeleteSharing
    || leaseMode == FileContentLeaseMode::NoWriteSharingForMutation)
  {
    effectiveFinalShareAccess &= ~static_cast<ULONG>(FILE_SHARE_WRITE);
  }
  if (
    leaseMode == FileContentLeaseMode::NoDeleteSharing
    || leaseMode == FileContentLeaseMode::NoWriteOrDeleteSharing)
  {
    effectiveFinalShareAccess &= ~static_cast<ULONG>(FILE_SHARE_DELETE);
  }
  if (
    leaseMode == FileContentLeaseMode::NoWriteSharingForMutation
    || leaseMode == FileContentLeaseMode::SharedReadForMutation)
  {
    effectiveFinalDesiredAccess |= DELETE;
  }
  if (leaseMode == FileContentLeaseMode::NoWriteOrDeleteSharing)
  {
    effectiveFinalDesiredAccess |= FILE_WRITE_DATA;
  }
  auto root = openRoot(
    *normalized,
    rootIsFinal ? static_cast<DWORD>(effectiveFinalDesiredAccess)
                : static_cast<DWORD>(
                    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE),
    rootIsFinal ? static_cast<DWORD>(effectiveFinalShareAccess)
                : static_cast<DWORD>(ancestorShareAccess));
  if (!root)
  {
    return std::unexpected(root.error());
  }

  std::vector<NativeFileHandle> ancestors;
  NativeFileHandle current = std::move(*root);
  std::filesystem::path currentPath(normalized->rootDosPath);
  auto currentAttributes = queryAttributes(current, currentPath, policy);
  if (!currentAttributes)
  {
    return std::unexpected(currentAttributes.error());
  }

  if (!rootIsFinal && rejectedReparsePoint(currentAttributes->attributes, currentAttributes->tag, policy.reparseAccess))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnauthorizedReparsePoint,
      FileIdentityOperation::OpenRoot,
      currentPath,
      NativeErrorDomain::None,
      0U,
      currentAttributes->tag));
  }
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (!rootIsFinal && (currentAttributes->attributes & kDirectoryAttribute) == 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnexpectedObjectType, FileIdentityOperation::OpenRoot, currentPath));
  }

  for (std::size_t index = 0U; index < normalized->components.size(); ++index)
  {
    ancestors.push_back(std::move(current));
    currentPath /= normalized->components[index];
    const bool isFinal = index + 1U == normalized->components.size();
    auto child = openChild(
      ancestors.back(),
      normalized->components[index],
      currentPath,
      isFinal ? effectiveFinalDesiredAccess
              : static_cast<ACCESS_MASK>(
                  FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE),
      isFinal ? effectiveFinalShareAccess : ancestorShareAccess,
      policy);
    if (!child)
    {
      return std::unexpected(child.error());
    }
    current = std::move(*child);
    currentAttributes = queryAttributes(current, currentPath, policy);
    if (!currentAttributes)
    {
      return std::unexpected(currentAttributes.error());
    }

    if (!isFinal && rejectedReparsePoint(currentAttributes->attributes, currentAttributes->tag, policy.reparseAccess))
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::UnauthorizedReparsePoint,
        FileIdentityOperation::OpenComponent,
        currentPath,
        NativeErrorDomain::None,
        0U,
        currentAttributes->tag));
    }
    if (!isFinal && (currentAttributes->attributes & kDirectoryAttribute) == 0U)
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::UnexpectedObjectType,
        FileIdentityOperation::OpenComponent,
        currentPath));
    }
  }

  if (normalized->requireDirectory && (currentAttributes->attributes & kDirectoryAttribute) == 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnexpectedObjectType,
      FileIdentityOperation::OpenComponent,
      currentPath));
  }

  return OpenedAnchoredPath{
    std::move(ancestors),
    std::move(current),
    *currentAttributes,
    std::filesystem::path(normalized->absoluteDosPath)};
}

[[nodiscard]] std::expected<OpenedAnchoredPath, FileIdentityError> openAnchoredRelativePath(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  const ACCESS_MASK finalDesiredAccess,
  const ULONG finalShareAccess,
  const FileInspectionPolicy& policy = {},
  const bool sequentialContentAccess = false,
  const FileContentLeaseMode leaseMode = FileContentLeaseMode::SharedRead,
  const ULONG finalCreateDisposition = FILE_OPEN)
{
  if (
    !authorizedRoot.handle.valid() || relativePath.empty() || relativePath.has_root_name()
    || relativePath.has_root_directory() || relativePath.is_absolute())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::InvalidPath, FileIdentityOperation::OpenRelative, relativePath));
  }

  std::vector<std::wstring> components;
  for (const std::filesystem::path& componentPath : relativePath)
  {
    const std::wstring component = componentPath.native();
    if (
      hasUnsupportedComponentSyntax(component)
      || component.size() > std::numeric_limits<USHORT>::max() / sizeof(wchar_t))
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::UnsupportedPathSyntax,
        FileIdentityOperation::OpenRelative,
        relativePath));
    }
    components.push_back(component);
  }
  if (components.empty())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::InvalidPath, FileIdentityOperation::OpenRelative, relativePath));
  }

  auto currentDuplicate = duplicateHandle(
    authorizedRoot.handle,
    authorizedRoot.identity.finalNormalizedPath,
    FileIdentityOperation::OpenRelative);
  if (!currentDuplicate)
  {
    return std::unexpected(currentDuplicate.error());
  }
  NativeFileHandle current = std::move(*currentDuplicate);
  auto currentMetadata =
    queryRequiredMetadata(current, authorizedRoot.identity.finalNormalizedPath, policy);
  if (!currentMetadata)
  {
    return std::unexpected(currentMetadata.error());
  }
  auto currentFinalPath = queryFinalPath(current, authorizedRoot.identity.finalNormalizedPath);
  if (!currentFinalPath)
  {
    return std::unexpected(currentFinalPath.error());
  }
  const PhysicalFileIdentity currentIdentity =
    identityFromMetadata(*currentMetadata, std::move(*currentFinalPath));
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    !samePhysicalFile(currentIdentity, authorizedRoot.identity)
    || currentIdentity.source != authorizedRoot.identity.source
    || rejectedReparsePoint(currentIdentity.attributes, currentIdentity.reparseTag, policy.reparseAccess)
    || (currentIdentity.attributes & kDirectoryAttribute) == 0U || currentIdentity.deletePending)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      authorizedRoot.identity.finalNormalizedPath));
  }

  std::vector<NativeFileHandle> ancestors;
  std::filesystem::path currentPath = authorizedRoot.identity.finalNormalizedPath;
  AttributeSnapshot currentAttributes{currentIdentity.attributes, currentIdentity.reparseTag};
  ACCESS_MASK effectiveFinalDesiredAccess = finalDesiredAccess;
  ULONG effectiveFinalShareAccess = finalShareAccess;
  if (leaseMode != FileContentLeaseMode::SharedRead)
  {
    effectiveFinalDesiredAccess |= FILE_READ_DATA;
  }
  if (leaseMode == FileContentLeaseMode::NoDeleteSharing)
  {
    effectiveFinalDesiredAccess |= FILE_WRITE_DATA;
  }
  if (
    leaseMode == FileContentLeaseMode::NoWriteSharing
    || leaseMode == FileContentLeaseMode::NoWriteOrDeleteSharing
    || leaseMode == FileContentLeaseMode::NoWriteSharingForMutation)
  {
    effectiveFinalShareAccess &= ~static_cast<ULONG>(FILE_SHARE_WRITE);
  }
  if (
    leaseMode == FileContentLeaseMode::NoDeleteSharing
    || leaseMode == FileContentLeaseMode::NoWriteOrDeleteSharing)
  {
    effectiveFinalShareAccess &= ~static_cast<ULONG>(FILE_SHARE_DELETE);
  }
  if (
    leaseMode == FileContentLeaseMode::NoWriteSharingForMutation
    || leaseMode == FileContentLeaseMode::SharedReadForMutation)
  {
    effectiveFinalDesiredAccess |= DELETE;
  }
  for (std::size_t index = 0U; index < components.size(); ++index)
  {
    ancestors.push_back(std::move(current));
    currentPath /= components[index];
    const bool isFinal = index + 1U == components.size();
    auto child = openChild(
      ancestors.back(),
      components[index],
      currentPath,
      isFinal ? effectiveFinalDesiredAccess
              : static_cast<ACCESS_MASK>(
                  FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE),
      isFinal ? effectiveFinalShareAccess
              : static_cast<ULONG>(FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE),
      policy,
      isFinal && sequentialContentAccess,
      isFinal ? finalCreateDisposition : FILE_OPEN);
    if (!child)
    {
      return std::unexpected(child.error());
    }
    current = std::move(*child);
    auto attributes = queryAttributes(current, currentPath, policy);
    if (!attributes)
    {
      return std::unexpected(attributes.error());
    }
    currentAttributes = *attributes;
    if (rejectedReparsePoint(currentAttributes.attributes, currentAttributes.tag, policy.reparseAccess))
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::UnauthorizedReparsePoint,
        FileIdentityOperation::OpenRelative,
        currentPath,
        NativeErrorDomain::None,
        0U,
        currentAttributes.tag));
    }
    if (!isFinal && (currentAttributes.attributes & kDirectoryAttribute) == 0U)
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::UnexpectedObjectType,
        FileIdentityOperation::OpenRelative,
        currentPath));
    }
  }

  return OpenedAnchoredPath{
    std::move(ancestors), std::move(current), currentAttributes, std::move(currentPath)};
}

[[nodiscard]] std::expected<FinalNormalizedPath, FileIdentityError> queryFinalPath(
  const NativeFileHandle& handle,
  const std::filesystem::path& path,
  const std::optional<ReparseTag> reparseTag)
{
  DWORD capacity = 512U;
  for (unsigned int attempt = 0U; attempt < 4U; ++attempt)
  {
    std::vector<wchar_t> buffer(capacity);
    const DWORD written = GetFinalPathNameByHandleW(
      windowsHandle(handle), buffer.data(), capacity, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (written == 0U)
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::FinalPathQueryFailed,
        FileIdentityOperation::QueryFinalPath,
        path,
        NativeErrorDomain::Win32,
        GetLastError(),
        reparseTag));
    }
    if (written < capacity)
    {
      return FinalNormalizedPath(std::wstring(buffer.data(), written));
    }
    if (written == std::numeric_limits<DWORD>::max())
    {
      break;
    }
    capacity = written + 1U;
  }
  return std::unexpected(makeError(
    FileIdentityErrorCode::FinalPathQueryFailed,
    FileIdentityOperation::QueryFinalPath,
    path,
    NativeErrorDomain::Win32,
    ERROR_INSUFFICIENT_BUFFER,
    reparseTag));
}

[[nodiscard]] std::expected<RequiredMetadata, FileIdentityError> queryRequiredMetadata(
  const NativeFileHandle& handle,
  const std::filesystem::path& path,
  const FileInspectionPolicy& policy)
{
  auto attributes = queryAttributes(handle, path, policy);
  if (!attributes)
  {
    return std::unexpected(attributes.error());
  }
  FILE_ID_INFO resolvedFileId{};
  if (attributes->source == PhysicalFileIdentity::Source::LegacyFileIndex)
  {
    resolvedFileId.VolumeSerialNumber = attributes->legacyInformation.volumeSerial;
    for (std::size_t index = 0U; index < sizeof(attributes->legacyInformation.fileId); ++index)
    {
      resolvedFileId.FileId.Identifier[index] = static_cast<BYTE>(
        attributes->legacyInformation.fileId >> static_cast<unsigned int>(index * 8U));
    }
  }
  else
  {
    auto fileId = queryHandleInfo<FILE_ID_INFO>(
      handle, FileIdInfo, FileIdentityOperation::QueryFileId, path, policy);
    if (fileId)
    {
      resolvedFileId = *fileId;
    }
    else
    {
      auto legacy = legacyFileInformationFallback(
        handle, path, FileIdentityOperation::QueryFileId, fileId.error(), policy);
      if (!legacy)
      {
        return std::unexpected(legacy.error());
      }
      if (legacy->attributes != attributes->attributes)
      {
        return std::unexpected(makeError(
          FileIdentityErrorCode::PathChangedDuringInspection,
          FileIdentityOperation::QueryFileId,
          path));
      }
      attributes->source = PhysicalFileIdentity::Source::LegacyFileIndex;
      attributes->legacyInformation = *legacy;
      resolvedFileId.VolumeSerialNumber = legacy->volumeSerial;
      for (std::size_t index = 0U; index < sizeof(legacy->fileId); ++index)
      {
        resolvedFileId.FileId.Identifier[index] =
          static_cast<BYTE>(legacy->fileId >> static_cast<unsigned int>(index * 8U));
      }
    }
  }
  auto basic = queryHandleInfo<FILE_BASIC_INFO>(
    handle, FileBasicInfo, FileIdentityOperation::QueryBasicInfo, path);
  if (!basic)
  {
    return std::unexpected(basic.error());
  }
  auto standard = queryHandleInfo<FILE_STANDARD_INFO>(
    handle, FileStandardInfo, FileIdentityOperation::QueryStandardInfo, path);
  if (!standard)
  {
    return std::unexpected(standard.error());
  }

  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  const bool directoryAttribute = (attributes->attributes & kDirectoryAttribute) != 0U;
  if (
    static_cast<FileAttributes>(basic->FileAttributes) != attributes->attributes
    || static_cast<bool>(standard->Directory) != directoryAttribute
    || standard->DeletePending != FALSE || standard->EndOfFile.QuadPart < 0)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::QueryStandardInfo,
      path,
      NativeErrorDomain::None,
      0U,
      attributes->tag));
  }

  return RequiredMetadata{resolvedFileId, *basic, *standard, *attributes};
}

[[nodiscard]] bool
  sameMetadataSnapshot(const RequiredMetadata& left, const RequiredMetadata& right) noexcept
{
  return left.fileId.VolumeSerialNumber == right.fileId.VolumeSerialNumber
         && std::memcmp(
              left.fileId.FileId.Identifier,
              right.fileId.FileId.Identifier,
              sizeof(left.fileId.FileId.Identifier))
              == 0
         && left.basic.ChangeTime.QuadPart == right.basic.ChangeTime.QuadPart
         && left.basic.FileAttributes == right.basic.FileAttributes
         && left.standard.EndOfFile.QuadPart == right.standard.EndOfFile.QuadPart
         && left.standard.NumberOfLinks == right.standard.NumberOfLinks
         && left.standard.DeletePending == right.standard.DeletePending
         && left.standard.Directory == right.standard.Directory
         && left.attributes == right.attributes;
}

[[nodiscard]] bool sameDirectoryNamespaceSnapshot(
  const RequiredMetadata& left, const RequiredMetadata& right) noexcept
{
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  const bool leftIsDirectory =
    (left.attributes.attributes & kDirectoryAttribute) != 0U && left.standard.Directory != FALSE;
  const bool rightIsDirectory =
    (right.attributes.attributes & kDirectoryAttribute) != 0U && right.standard.Directory != FALSE;
  return left.fileId.VolumeSerialNumber == right.fileId.VolumeSerialNumber
         && std::memcmp(
              left.fileId.FileId.Identifier,
              right.fileId.FileId.Identifier,
              sizeof(left.fileId.FileId.Identifier))
              == 0
         && leftIsDirectory && rightIsDirectory && left.standard.DeletePending == FALSE
         && right.standard.DeletePending == FALSE
         && left.basic.FileAttributes == right.basic.FileAttributes
         && left.attributes == right.attributes;
}

[[nodiscard]] PhysicalFileIdentity
  identityFromMetadata(const RequiredMetadata& metadata, FinalNormalizedPath finalPath)
{
  FileId128 fileId{};
  static_assert(sizeof(metadata.fileId.FileId.Identifier) == fileId.size());
  std::memcpy(fileId.data(), metadata.fileId.FileId.Identifier, fileId.size());
  return PhysicalFileIdentity{
    static_cast<VolumeSerial>(metadata.fileId.VolumeSerialNumber),
    fileId,
    static_cast<ChangeTime>(metadata.basic.ChangeTime.QuadPart),
    static_cast<FileSize>(metadata.standard.EndOfFile.QuadPart),
    static_cast<LinkCount>(metadata.standard.NumberOfLinks),
    metadata.standard.DeletePending != FALSE,
    std::move(finalPath),
    metadata.attributes.attributes,
    metadata.attributes.tag,
    metadata.attributes.source};
}

[[nodiscard]] std::expected<std::vector<PhysicalFileIdentity>, FileIdentityError>
  identitiesForHandles(
    const std::vector<NativeFileHandle>& handles,
    const std::filesystem::path& requestedPath,
    const FileInspectionPolicy& policy = {})
{
  std::vector<PhysicalFileIdentity> identities;
  identities.reserve(handles.size());
  for (const NativeFileHandle& handle : handles)
  {
    auto metadata = queryRequiredMetadata(handle, requestedPath, policy);
    if (!metadata)
    {
      return std::unexpected(metadata.error());
    }
    auto finalPath = queryFinalPath(handle, requestedPath);
    if (!finalPath)
    {
      return std::unexpected(finalPath.error());
    }
    identities.push_back(identityFromMetadata(*metadata, std::move(*finalPath)));
  }
  return identities;
}

[[nodiscard]] bool sameAuthorizedSnapshot(
  const PhysicalFileIdentity& current, const PhysicalFileIdentity& expected) noexcept
{
  return samePhysicalFile(current, expected) && current.source == expected.source
         && current.changeTime == expected.changeTime && current.sizeBytes == expected.sizeBytes
         && current.linkCount == expected.linkCount && current.reparseTag == expected.reparseTag
         && !current.deletePending && !expected.deletePending
         && isReparsePoint(current.attributes) == isReparsePoint(expected.attributes);
}

[[nodiscard]] std::wstring comparableDosPath(std::wstring path)
{
  constexpr std::wstring_view kExtendedUncPrefix = L"\\\\?\\UNC\\";
  constexpr std::wstring_view kExtendedPrefix = L"\\\\?\\";
  if (startsWithAsciiInsensitive(path, kExtendedUncPrefix))
  {
    return L"\\\\" + path.substr(kExtendedUncPrefix.size());
  }
  if (startsWithAsciiInsensitive(path, kExtendedPrefix))
  {
    path.erase(0U, kExtendedPrefix.size());
  }
  return path;
}

[[nodiscard]] bool
  equalDosPathAsciiInsensitive(const std::wstring_view left, const std::wstring_view right) noexcept
{
  return left.size() == right.size() && startsWithAsciiInsensitive(left, right);
}

[[nodiscard]] bool finalTagAllowed(const ReparseTag tag, const FileInspectionPolicy policy) noexcept
{
  return std::ranges::find(policy.allowedFinalReparseTags, tag)
         != policy.allowedFinalReparseTags.end();
}

#endif

}  // namespace

NativeFileHandle::NativeFileHandle(const native_handle_type ownedHandle) noexcept
{
#ifdef _WIN32
  if (isValidNativeHandleValue(ownedHandle))
  {
    m_handle = ownedHandle;
  }
#else
  static_cast<void>(ownedHandle);
#endif
}

NativeFileHandle::~NativeFileHandle()
{
  reset();
}

NativeFileHandle::NativeFileHandle(NativeFileHandle&& other) noexcept : m_handle(other.release())
{}

NativeFileHandle& NativeFileHandle::operator=(NativeFileHandle&& other) noexcept
{
  if (this != &other)
  {
    reset(other.release());
  }
  return *this;
}

bool NativeFileHandle::valid() const noexcept
{
#ifdef _WIN32
  return isValidNativeHandleValue(m_handle);
#else
  return false;
#endif
}

NativeFileHandle::operator bool() const noexcept
{
  return valid();
}

NativeFileHandle::native_handle_type NativeFileHandle::release() noexcept
{
  return std::exchange(m_handle, invalidNativeHandle());
}

void NativeFileHandle::reset(const native_handle_type replacement) noexcept
{
#ifdef _WIN32
  const native_handle_type normalizedReplacement =
    isValidNativeHandleValue(replacement) ? replacement : invalidNativeHandle();
  if (m_handle == normalizedReplacement)
  {
    return;
  }
  if (valid())
  {
    static_cast<void>(CloseHandle(reinterpret_cast<HANDLE>(m_handle)));
  }
  m_handle = normalizedReplacement;
#else
  static_cast<void>(replacement);
  m_handle = invalidNativeHandle();
#endif
}

FileInspectionResult
  inspectPhysicalFile(
    const std::filesystem::path& path,
    const FileInspectionPolicy policy,
    const FileContentLeaseMode leaseMode)
{
#ifdef _WIN32
  auto opened = openAnchoredPath(
    path,
    FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    policy,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    std::numeric_limits<std::size_t>::max(),
    leaseMode);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }

  if (
    isReparsePoint(opened->attributes.attributes)
    && rejectedReparsePoint(opened->attributes.attributes, opened->attributes.tag, policy.reparseAccess)
    && !finalTagAllowed(opened->attributes.tag, policy))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnauthorizedReparsePoint,
      FileIdentityOperation::QueryAttributesAndTag,
      opened->normalizedInputPath,
      NativeErrorDomain::None,
      0U,
      opened->attributes.tag));
  }

  auto first = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  const auto finalPath = queryFinalPath(
    opened->target,
    opened->normalizedInputPath,
    isReparsePoint(opened->attributes.attributes)
      ? std::optional<ReparseTag>(opened->attributes.tag)
      : std::nullopt);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  auto second = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameMetadataSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::QueryFileId,
      opened->normalizedInputPath,
      NativeErrorDomain::None,
      0U,
      opened->attributes.tag));
  }

  PhysicalFileIdentity identity = identityFromMetadata(*first, *finalPath);
  auto ancestorIdentities = identitiesForHandles(opened->ancestors, path, policy);
  if (!ancestorIdentities)
  {
    return std::unexpected(ancestorIdentities.error());
  }
  return InspectedFile{
    std::move(opened->target),
    std::move(opened->ancestors),
    std::move(*ancestorIdentities),
    std::move(identity),
    leaseMode, policy.reparseAccess};
#else
  static_cast<void>(policy);
  static_cast<void>(leaseMode);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::None,
      NativeErrorDomain::None,
      0U,
      path,
      std::nullopt});
#endif
}

FileInspectionResult
  inspectPhysicalFileById(const InspectedFile& volumeHandleHint, const FileId128& fileId)
{
#ifdef _WIN32
  const std::filesystem::path& hintPath = volumeHandleHint.identity.finalNormalizedPath;
  if (volumeHandleHint.identity.source != PhysicalFileIdentity::Source::ExtendedFileId)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::MetadataQueryFailed,
      FileIdentityOperation::QueryFileId,
      hintPath,
      NativeErrorDomain::Win32,
      ERROR_NOT_SUPPORTED));
  }
  if (!volumeHandleHint.handle.valid())
  {
    return std::unexpected(
      makeError(FileIdentityErrorCode::OpenFailed, FileIdentityOperation::OpenRoot, hintPath));
  }
  const PhysicalIdentityResult currentHint = queryPhysicalFileHandle(volumeHandleHint);
  if (
    !currentHint || !samePhysicalFile(*currentHint, volumeHandleHint.identity)
    || currentHint->deletePending)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRoot,
      hintPath));
  }

  FILE_ID_DESCRIPTOR descriptor{};
  descriptor.dwSize = sizeof(descriptor);
  descriptor.Type = ExtendedFileIdType;
  static_assert(sizeof(descriptor.ExtendedFileId.Identifier) == sizeof(FileId128));
  std::memcpy(descriptor.ExtendedFileId.Identifier, fileId.data(), fileId.size());
  const HANDLE rawFile = OpenFileById(
    windowsHandle(volumeHandleHint.handle),
    &descriptor,
    FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    0U);
  if (rawFile == INVALID_HANDLE_VALUE)
  {
    return std::unexpected(openError(
      FileIdentityOperation::OpenRelative, hintPath, NativeErrorDomain::Win32, GetLastError()));
  }
  NativeFileHandle openedFile(nativeHandleValue(rawFile));
  auto attributes = queryAttributes(openedFile, hintPath);
  if (!attributes)
  {
    return std::unexpected(attributes.error());
  }
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    isReparsePoint(attributes->attributes) || (attributes->attributes & kDirectoryAttribute) != 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnexpectedObjectType,
      FileIdentityOperation::OpenRelative,
      hintPath,
      NativeErrorDomain::None,
      0U,
      attributes->tag));
  }
  const auto first = queryRequiredMetadata(openedFile, hintPath);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  auto finalPath = queryFinalPath(openedFile, hintPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  const auto second = queryRequiredMetadata(openedFile, hintPath);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameMetadataSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::QueryFileId,
      hintPath));
  }
  PhysicalFileIdentity identity = identityFromMetadata(*first, std::move(*finalPath));
  if (
    identity.source != PhysicalFileIdentity::Source::ExtendedFileId
    || identity.volumeSerial != currentHint->volumeSerial || identity.fileId != fileId
    || identity.deletePending)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::QueryFileId,
      hintPath));
  }
  return InspectedFile{std::move(openedFile), {}, {}, std::move(identity)};
#else
  static_cast<void>(volumeHandleHint);
  static_cast<void>(fileId);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::OpenRelative,
      NativeErrorDomain::None,
      0U,
      volumeHandleHint.identity.finalNormalizedPath,
      std::nullopt});
#endif
}

FileInspectionResult inspectPhysicalDirectoryForTraversal(
  const std::filesystem::path& path, const FileInspectionPolicy policy)
{
#ifdef _WIN32
  auto opened = openAnchoredPath(
    path,
    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    policy,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    rejectedReparsePoint(opened->attributes.attributes, opened->attributes.tag, policy.reparseAccess)
    || (opened->attributes.attributes & kDirectoryAttribute) == 0U)
  {
    return std::unexpected(makeError(
      rejectedReparsePoint(opened->attributes.attributes, opened->attributes.tag, policy.reparseAccess)
        ? FileIdentityErrorCode::UnauthorizedReparsePoint
        : FileIdentityErrorCode::UnexpectedObjectType,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath,
      NativeErrorDomain::None,
      0U,
      opened->attributes.tag));
  }
  auto first = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  auto finalPath = queryFinalPath(opened->target, opened->normalizedInputPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  auto second = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameMetadataSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }
  PhysicalFileIdentity identity = identityFromMetadata(*first, std::move(*finalPath));
  auto ancestorIdentities = identitiesForHandles(opened->ancestors, path, policy);
  if (!ancestorIdentities)
  {
    return std::unexpected(ancestorIdentities.error());
  }
  return InspectedFile{
    std::move(opened->target),
    std::move(opened->ancestors),
    std::move(*ancestorIdentities),
    std::move(identity), FileContentLeaseMode::SharedRead, policy.reparseAccess};
#else
  static_cast<void>(policy);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::OpenRelative,
      NativeErrorDomain::None,
      0U,
      path,
      std::nullopt});
#endif
}

FileInspectionResult inspectPhysicalDirectoryForNamespaceLease(
  const std::filesystem::path& path,
  const std::size_t maximumHandles,
  const FileInspectionPolicy policy)
{
#ifdef _WIN32
  auto opened = openAnchoredPath(
    path,
    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_DELETE,
    policy,
    FILE_SHARE_READ | FILE_SHARE_DELETE,
    maximumHandles);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    isReparsePoint(opened->attributes.attributes)
    || (opened->attributes.attributes & kDirectoryAttribute) == 0U)
  {
    return std::unexpected(makeError(
      isReparsePoint(opened->attributes.attributes)
        ? FileIdentityErrorCode::UnauthorizedReparsePoint
        : FileIdentityErrorCode::UnexpectedObjectType,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath,
      NativeErrorDomain::None,
      0U,
      opened->attributes.tag));
  }

  auto first = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  auto finalPath = queryFinalPath(opened->target, opened->normalizedInputPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  auto second = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameDirectoryNamespaceSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }

  PhysicalFileIdentity identity = identityFromMetadata(*first, std::move(*finalPath));
  auto ancestorIdentities = identitiesForHandles(opened->ancestors, path, policy);
  if (!ancestorIdentities)
  {
    return std::unexpected(ancestorIdentities.error());
  }
  return InspectedFile{
    std::move(opened->target),
    std::move(opened->ancestors),
    std::move(*ancestorIdentities),
    std::move(identity)};
#else
  static_cast<void>(maximumHandles);
  static_cast<void>(policy);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::OpenRelative,
      NativeErrorDomain::None,
      0U,
      path,
      std::nullopt});
#endif
}

FileInspectionResult inspectPhysicalChildForRead(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  const FileInspectionPolicy policy,
  const FileContentLeaseMode leaseMode)
{
#ifdef _WIN32
  auto opened = openAnchoredRelativePath(
    authorizedRoot,
    relativePath,
    FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    policy,
    true,
    leaseMode);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }

  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    rejectedReparsePoint(opened->attributes.attributes, opened->attributes.tag, policy.reparseAccess)
    || (opened->attributes.attributes & kDirectoryAttribute) != 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnexpectedObjectType,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }

  auto first = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  auto finalPath = queryFinalPath(opened->target, opened->normalizedInputPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  auto second = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameMetadataSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }

  PhysicalFileIdentity identity = identityFromMetadata(*first, std::move(*finalPath));
  auto ancestorIdentities = identitiesForHandles(opened->ancestors, relativePath, policy);
  if (!ancestorIdentities)
  {
    return std::unexpected(ancestorIdentities.error());
  }
  return InspectedFile{
    std::move(opened->target),
    std::move(opened->ancestors),
    std::move(*ancestorIdentities),
    std::move(identity),
    leaseMode, policy.reparseAccess};
#else
  static_cast<void>(authorizedRoot);
  static_cast<void>(policy);
  static_cast<void>(leaseMode);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::OpenRelative,
      NativeErrorDomain::None,
      0U,
      relativePath,
      std::nullopt});
#endif
}

FileInspectionResult inspectPhysicalChildForMetadata(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  const FileInspectionPolicy policy)
{
#ifdef _WIN32
  auto opened = openAnchoredRelativePath(
    authorizedRoot,
    relativePath,
    FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    policy,
    false);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }

  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    rejectedReparsePoint(opened->attributes.attributes, opened->attributes.tag, policy.reparseAccess)
    || (opened->attributes.attributes & kDirectoryAttribute) != 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnexpectedObjectType,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }

  auto first = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  auto finalPath = queryFinalPath(opened->target, opened->normalizedInputPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  auto second = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameMetadataSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }

  PhysicalFileIdentity identity = identityFromMetadata(*first, std::move(*finalPath));
  auto ancestorIdentities = identitiesForHandles(opened->ancestors, relativePath, policy);
  if (!ancestorIdentities)
  {
    return std::unexpected(ancestorIdentities.error());
  }
  return InspectedFile{
    std::move(opened->target),
    std::move(opened->ancestors),
    std::move(*ancestorIdentities),
    std::move(identity),
    FileContentLeaseMode::SharedRead, policy.reparseAccess};
#else
  static_cast<void>(authorizedRoot);
  static_cast<void>(policy);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::OpenRelative,
      NativeErrorDomain::None,
      0U,
      relativePath,
      std::nullopt});
#endif
}

FileInspectionResult inspectPhysicalChildForReadFromDirectoryProof(
  const InspectedFile& authorizedRoot,
  const InspectedFile& authorizedDirectory,
  const std::filesystem::path& leafName,
  const FileInspectionPolicy policy,
  const FileContentLeaseMode leaseMode)
{
#ifdef _WIN32
  if (
    leafName.empty() || leafName.is_absolute() || leafName.has_root_name()
    || leafName.has_root_directory() || leafName.has_parent_path()
    || authorizedDirectory.ancestorHandles.size()
         != authorizedDirectory.ancestorIdentities.size()
    || authorizedDirectory.ancestorIdentities.empty()
    || !samePhysicalFile(authorizedDirectory.ancestorIdentities.front(), authorizedRoot.identity)
    || authorizedDirectory.ancestorIdentities.front().source != authorizedRoot.identity.source)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::InvalidPath, FileIdentityOperation::OpenRelative, leafName));
  }

  const PhysicalIdentityResult currentDirectory = queryPhysicalFileHandle(authorizedDirectory);
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    !currentDirectory
    || !samePhysicalFile(*currentDirectory, authorizedDirectory.identity)
    || currentDirectory->source != authorizedDirectory.identity.source
    || currentDirectory->deletePending || rejectedReparsePoint(currentDirectory->attributes, currentDirectory->reparseTag, policy.reparseAccess)
    || (currentDirectory->attributes & kDirectoryAttribute) == 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      leafName));
  }

  auto opened = openAnchoredRelativePath(
    authorizedDirectory,
    leafName,
    FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    policy,
    true,
    leaseMode);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }
  if (opened->ancestors.size() != 1U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::InvalidPath, FileIdentityOperation::OpenRelative, leafName));
  }
  if (
    rejectedReparsePoint(opened->attributes.attributes, opened->attributes.tag, policy.reparseAccess)
    || (opened->attributes.attributes & kDirectoryAttribute) != 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnexpectedObjectType,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }

  auto first = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  auto finalPath = queryFinalPath(opened->target, opened->normalizedInputPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  auto second = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameMetadataSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }

  std::vector<NativeFileHandle> ancestors;
  ancestors.reserve(authorizedDirectory.ancestorHandles.size() + 1U);
  for (const NativeFileHandle& handle : authorizedDirectory.ancestorHandles)
  {
    auto duplicate = duplicateHandle(
      handle, authorizedDirectory.identity.finalNormalizedPath, FileIdentityOperation::OpenRelative);
    if (!duplicate)
    {
      return std::unexpected(duplicate.error());
    }
    ancestors.push_back(std::move(*duplicate));
  }
  ancestors.push_back(std::move(opened->ancestors.front()));

  std::vector<PhysicalFileIdentity> ancestorIdentities =
    authorizedDirectory.ancestorIdentities;
  ancestorIdentities.push_back(*currentDirectory);
  PhysicalFileIdentity identity = identityFromMetadata(*first, std::move(*finalPath));
  return InspectedFile{
    std::move(opened->target),
    std::move(ancestors),
    std::move(ancestorIdentities),
    std::move(identity),
    leaseMode, policy.reparseAccess};
#else
  static_cast<void>(authorizedRoot);
  static_cast<void>(authorizedDirectory);
  static_cast<void>(leafName);
  static_cast<void>(policy);
  static_cast<void>(leaseMode);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::OpenRelative,
      NativeErrorDomain::None,
      0U,
      leafName,
      std::nullopt});
#endif
}

FileInspectionResult inspectPhysicalDirectoryChildForTraversal(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  const FileInspectionPolicy policy)
{
#ifdef _WIN32
  auto opened = openAnchoredRelativePath(
    authorizedRoot,
    relativePath,
    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    policy);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }

  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    rejectedReparsePoint(opened->attributes.attributes, opened->attributes.tag, policy.reparseAccess)
    || (opened->attributes.attributes & kDirectoryAttribute) == 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnexpectedObjectType,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }
  auto first = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  auto finalPath = queryFinalPath(opened->target, opened->normalizedInputPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  auto second = queryRequiredMetadata(opened->target, opened->normalizedInputPath, policy);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameMetadataSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }
  PhysicalFileIdentity identity = identityFromMetadata(*first, std::move(*finalPath));
  auto ancestorIdentities = identitiesForHandles(opened->ancestors, relativePath, policy);
  if (!ancestorIdentities)
  {
    return std::unexpected(ancestorIdentities.error());
  }
  return InspectedFile{
    std::move(opened->target),
    std::move(opened->ancestors),
    std::move(*ancestorIdentities),
    std::move(identity), FileContentLeaseMode::SharedRead, policy.reparseAccess};
#else
  static_cast<void>(authorizedRoot);
  static_cast<void>(policy);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::OpenRelative,
      NativeErrorDomain::None,
      0U,
      relativePath,
      std::nullopt});
#endif
}

FileInspectionResult inspectPhysicalChildForMutation(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  const PhysicalFileIdentity& expectedIdentity)
{
#ifdef _WIN32
  auto opened = openAnchoredRelativePath(
    authorizedRoot,
    relativePath,
    DELETE | FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_DELETE,
    {},
    false,
    FileContentLeaseMode::NoWriteSharingForMutation);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    isReparsePoint(opened->attributes.attributes)
    || (opened->attributes.attributes & kDirectoryAttribute) != 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnexpectedObjectType,
      FileIdentityOperation::OpenForMutation,
      opened->normalizedInputPath));
  }
  auto first = queryRequiredMetadata(opened->target, opened->normalizedInputPath);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  auto finalPath = queryFinalPath(opened->target, opened->normalizedInputPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  auto second = queryRequiredMetadata(opened->target, opened->normalizedInputPath);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameMetadataSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenForMutation,
      opened->normalizedInputPath));
  }
  PhysicalFileIdentity identity = identityFromMetadata(*first, std::move(*finalPath));
  if (!sameAuthorizedSnapshot(identity, expectedIdentity))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenForMutation,
      opened->normalizedInputPath));
  }
  auto ancestorIdentities = identitiesForHandles(opened->ancestors, relativePath);
  if (!ancestorIdentities)
  {
    return std::unexpected(ancestorIdentities.error());
  }
  return InspectedFile{
    std::move(opened->target),
    std::move(opened->ancestors),
    std::move(*ancestorIdentities),
    std::move(identity),
    FileContentLeaseMode::NoWriteSharingForMutation};
#else
  static_cast<void>(authorizedRoot);
  static_cast<void>(expectedIdentity);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::OpenForMutation,
      NativeErrorDomain::None,
      0U,
      relativePath,
      std::nullopt});
#endif
}

FileInspectionResult createPhysicalChildForMutation(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  const FileContentLeaseMode leaseMode)
{
#ifdef _WIN32
  const ULONG createShareAccess =
    leaseMode == FileContentLeaseMode::NoDeleteSharing
      ? static_cast<ULONG>(FILE_SHARE_READ | FILE_SHARE_WRITE)
      : static_cast<ULONG>(FILE_SHARE_READ);
  auto opened = openAnchoredRelativePath(
    authorizedRoot,
    relativePath,
    FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    createShareAccess,
    {},
    false,
    leaseMode,
    FILE_CREATE);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    isReparsePoint(opened->attributes.attributes)
    || (opened->attributes.attributes & kDirectoryAttribute) != 0U)
  {
    return std::unexpected(makeError(
      isReparsePoint(opened->attributes.attributes)
        ? FileIdentityErrorCode::UnauthorizedReparsePoint
        : FileIdentityErrorCode::UnexpectedObjectType,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath,
      NativeErrorDomain::None,
      0U,
      opened->attributes.tag));
  }
  auto first = queryRequiredMetadata(opened->target, opened->normalizedInputPath);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  auto finalPath = queryFinalPath(opened->target, opened->normalizedInputPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  auto second = queryRequiredMetadata(opened->target, opened->normalizedInputPath);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameMetadataSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      opened->normalizedInputPath));
  }
  PhysicalFileIdentity identity = identityFromMetadata(*first, std::move(*finalPath));
  auto ancestorIdentities = identitiesForHandles(opened->ancestors, relativePath);
  if (!ancestorIdentities)
  {
    return std::unexpected(ancestorIdentities.error());
  }
  return InspectedFile{
    std::move(opened->target),
    std::move(opened->ancestors),
    std::move(*ancestorIdentities),
    std::move(identity),
    leaseMode};
#else
  static_cast<void>(authorizedRoot);
  static_cast<void>(leaseMode);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::OpenRelative,
      NativeErrorDomain::None,
      0U,
      relativePath,
      std::nullopt});
#endif
}

PhysicalFileSeekResult rewindPhysicalFileHandle(InspectedFile& openedFile)
{
#ifdef _WIN32
  if (!openedFile.handle.valid())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::OpenFailed,
      FileIdentityOperation::SeekContent,
      openedFile.identity.finalNormalizedPath));
  }
  LARGE_INTEGER beginning{};
  if (!SetFilePointerEx(windowsHandle(openedFile.handle), beginning, nullptr, FILE_BEGIN))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::SeekFailed,
      FileIdentityOperation::SeekContent,
      openedFile.identity.finalNormalizedPath,
      NativeErrorDomain::Win32,
      GetLastError()));
  }
  return {};
#else
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::SeekContent,
      NativeErrorDomain::None,
      0U,
      openedFile.identity.finalNormalizedPath,
      std::nullopt});
#endif
}

PhysicalFileReadResult
  readPhysicalFileHandle(InspectedFile& openedFile, const std::span<std::byte> buffer)
{
#ifdef _WIN32
  if (!openedFile.handle.valid())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::OpenFailed,
      FileIdentityOperation::ReadContent,
      openedFile.identity.finalNormalizedPath));
  }
  if (buffer.empty())
  {
    return std::size_t{0};
  }
  const DWORD requested =
    static_cast<DWORD>(std::min<std::size_t>(buffer.size(), std::numeric_limits<DWORD>::max()));
  DWORD bytesRead = 0U;
  if (!ReadFile(windowsHandle(openedFile.handle), buffer.data(), requested, &bytesRead, nullptr))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::ReadFailed,
      FileIdentityOperation::ReadContent,
      openedFile.identity.finalNormalizedPath,
      NativeErrorDomain::Win32,
      GetLastError()));
  }
  return static_cast<std::size_t>(bytesRead);
#else
  static_cast<void>(buffer);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::ReadContent,
      NativeErrorDomain::None,
      0U,
      openedFile.identity.finalNormalizedPath,
      std::nullopt});
#endif
}

PhysicalFileHandleResult duplicatePhysicalFileHandle(const InspectedFile& openedFile)
{
#ifdef _WIN32
  return duplicateHandle(
    openedFile.handle, openedFile.identity.finalNormalizedPath, FileIdentityOperation::ReadContent);
#else
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::ReadContent,
      NativeErrorDomain::None,
      0U,
      openedFile.identity.finalNormalizedPath,
      std::nullopt});
#endif
}

FileInspectionResult openPhysicalFileForMutation(
  const std::filesystem::path& path,
  const PhysicalFileIdentity& expectedIdentity,
  const FileContentLeaseMode leaseMode)
{
#ifdef _WIN32
  auto opened = openAnchoredPath(
    path,
    DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_DELETE,
    {},
    FILE_SHARE_READ | FILE_SHARE_WRITE,
    std::numeric_limits<std::size_t>::max(),
    leaseMode);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }
  constexpr FileAttributes kDirectoryAttribute = 0x00000010U;
  if (
    isReparsePoint(opened->attributes.attributes)
    || (opened->attributes.attributes & kDirectoryAttribute) != 0U)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::UnexpectedObjectType, FileIdentityOperation::OpenForMutation, path));
  }
  auto first = queryRequiredMetadata(opened->target, path);
  if (!first)
  {
    return std::unexpected(first.error());
  }
  auto finalPath = queryFinalPath(opened->target, path);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  auto second = queryRequiredMetadata(opened->target, path);
  if (!second)
  {
    return std::unexpected(second.error());
  }
  if (!sameMetadataSnapshot(*first, *second))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenForMutation,
      path));
  }
  PhysicalFileIdentity identity = identityFromMetadata(*first, std::move(*finalPath));
  if (!sameAuthorizedSnapshot(identity, expectedIdentity))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenForMutation,
      path));
  }
  auto ancestorIdentities = identitiesForHandles(opened->ancestors, path);
  if (!ancestorIdentities)
  {
    return std::unexpected(ancestorIdentities.error());
  }
  return InspectedFile{
    std::move(opened->target),
    std::move(opened->ancestors),
    std::move(*ancestorIdentities),
    std::move(identity),
    leaseMode};
#else
  static_cast<void>(expectedIdentity);
  static_cast<void>(leaseMode);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::OpenForMutation,
      NativeErrorDomain::None,
      0U,
      path,
      std::nullopt});
#endif
}
PhysicalIdentityResult queryPhysicalFileHandle(const InspectedFile& openedFile)
{
#ifdef _WIN32
  if (!openedFile.handle.valid())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::OpenFailed,
      FileIdentityOperation::QueryFileId,
      openedFile.identity.finalNormalizedPath));
  }
  auto metadata = queryRequiredMetadata(openedFile.handle, openedFile.identity.finalNormalizedPath);
  if (!metadata)
  {
    return std::unexpected(metadata.error());
  }
  auto finalPath = queryFinalPath(openedFile.handle, openedFile.identity.finalNormalizedPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  PhysicalFileIdentity current = identityFromMetadata(*metadata, std::move(*finalPath));
  if (!sameObjectAfterHandleRename(openedFile.identity, current))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::QueryFileId,
      openedFile.identity.finalNormalizedPath));
  }
  return current;
#else
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::QueryFileId,
      NativeErrorDomain::None,
      0U,
      openedFile.identity.finalNormalizedPath,
      std::nullopt});
#endif
}

PhysicalIdentityResult refreshPhysicalFileHandle(const InspectedFile& openedFile)
{
#ifdef _WIN32
  if (!openedFile.handle.valid())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::OpenFailed,
      FileIdentityOperation::QueryFileId,
      openedFile.identity.finalNormalizedPath));
  }
  auto metadata = queryRequiredMetadata(openedFile.handle, openedFile.identity.finalNormalizedPath);
  if (!metadata)
  {
    return std::unexpected(metadata.error());
  }
  auto finalPath = queryFinalPath(openedFile.handle, openedFile.identity.finalNormalizedPath);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  PhysicalFileIdentity current = identityFromMetadata(*metadata, std::move(*finalPath));
  if (current.deletePending || !samePhysicalFile(current, openedFile.identity))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::QueryFileId,
      openedFile.identity.finalNormalizedPath));
  }
  return current;
#else
  static_cast<void>(openedFile);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::QueryFileId,
      NativeErrorDomain::None,
      0U,
      openedFile.identity.finalNormalizedPath,
      std::nullopt});
#endif
}

PhysicalIdentityResult revalidatePhysicalFileHandle(
  const InspectedFile& openedFile, const std::function<void()>& peakHandleObserver)
{
#ifdef _WIN32
  auto current = queryPhysicalFileHandle(openedFile);
  if (!current)
  {
    return std::unexpected(current.error());
  }
  // Reopen the locator that was authorized when this handle was created. Using
  // the handle's current final path would tautologically accept a source that
  // was moved to a different parent after authorization.
  auto locator = inspectPhysicalFile(
    openedFile.identity.finalNormalizedPath, {}, openedFile.contentLeaseMode);
  if (locator && peakHandleObserver)
  {
    peakHandleObserver();
  }
  if (
    !locator || !sameAuthorizedSnapshot(locator->identity, *current)
    || current->finalNormalizedPath != openedFile.identity.finalNormalizedPath
    || locator->identity.finalNormalizedPath != openedFile.identity.finalNormalizedPath)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::QueryFinalPath,
      current->finalNormalizedPath));
  }
  return *current;
#else
  static_cast<void>(peakHandleObserver);
  return queryPhysicalFileHandle(openedFile);
#endif
}
FileInspectionResult renamePhysicalFileByHandle(
  InspectedFile openedFile,
  const std::filesystem::path& destinationPath,
  const HandleRenamePolicy policy,
  const HandleRenameTestingHooks* testingHooks,
  const std::function<void()>& peakHandleObserver)
{
#ifdef _WIN32
  if (
    !openedFile.handle.valid() || openedFile.ancestorHandles.empty()
    || openedFile.ancestorIdentities.size() != openedFile.ancestorHandles.size())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::OpenFailed, FileIdentityOperation::RenameByHandle, destinationPath));
  }
  if (
    policy == HandleRenamePolicy::SameDirectoryOnly
    && !revalidatePhysicalFileHandle(openedFile, peakHandleObserver))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::RenameByHandle,
      destinationPath));
  }

  auto normalizedDestination = normalizePath(destinationPath);
  if (!normalizedDestination)
  {
    return std::unexpected(normalizedDestination.error());
  }
  const std::filesystem::path destination(normalizedDestination->absoluteDosPath);
  const std::filesystem::path destinationParentPath = destination.parent_path();
  const std::wstring destinationLeaf = destination.filename().native();
  if (destinationParentPath.empty() || destinationLeaf.empty())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::RenameFailed, FileIdentityOperation::RenameByHandle, destinationPath));
  }

  auto destinationParent = inspectPhysicalFile(destinationParentPath);
  if (
    !destinationParent
    || !samePhysicalFile(destinationParent->identity, openedFile.ancestorIdentities.back())
    || destinationParent->identity.source != openedFile.ancestorIdentities.back().source)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::RenameByHandle,
      destinationPath));
  }
  if (peakHandleObserver)
  {
    peakHandleObserver();
  }
  destinationParent->handle.reset();
  destinationParent->ancestorHandles.clear();
  destinationParent->ancestorIdentities.clear();
  if (testingHooks != nullptr && testingHooks->afterDestinationParentValidation)
  {
    testingHooks->afterDestinationParentValidation();
  }

  const std::size_t destinationBytes = destinationLeaf.size() * sizeof(wchar_t);
  if (destinationBytes > std::numeric_limits<DWORD>::max())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::RenameFailed, FileIdentityOperation::RenameByHandle, destinationPath));
  }
  const NativeApi& api = nativeApi();
  if (api.setInformationFile == nullptr)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::NativeApiUnavailable,
      FileIdentityOperation::RenameByHandle,
      destinationPath));
  }
  std::vector<std::byte> renameBuffer(offsetof(FILE_RENAME_INFO, FileName) + destinationBytes);
  auto* renameInfo = reinterpret_cast<FILE_RENAME_INFO*>(renameBuffer.data());
  renameInfo->ReplaceIfExists = FALSE;
  renameInfo->RootDirectory = windowsHandle(openedFile.ancestorHandles.back());
  renameInfo->FileNameLength = static_cast<DWORD>(destinationBytes);
  std::memcpy(renameInfo->FileName, destinationLeaf.data(), destinationBytes);
  IO_STATUS_BLOCK ioStatus{};
  NTSTATUS renameStatus{};
  // A just-retired destination can remain delete-pending briefly while a
  // shared reader closes. Retrying the same no-replace, parent-relative
  // operation is safe because both the source identity and parent namespace
  // handles remain held throughout the bounded retry window.
  constexpr int kSharingRetryCount = 50;
  for (int attempt = 0; attempt <= kSharingRetryCount; ++attempt)
  {
    renameStatus = api.setInformationFile(
      windowsHandle(openedFile.handle),
      &ioStatus,
      renameInfo,
      static_cast<ULONG>(renameBuffer.size()),
      static_cast<FILE_INFORMATION_CLASS>(10));
    if (renameStatus >= 0 || attempt == kSharingRetryCount)
    {
      break;
    }
    const std::uint32_t retryError = api.statusToDosError != nullptr
                                       ? api.statusToDosError(renameStatus)
                                       : static_cast<std::uint32_t>(renameStatus);
    if (retryError != ERROR_SHARING_VIOLATION && retryError != ERROR_ACCESS_DENIED)
    {
      break;
    }
    Sleep(10);
  }
  if (renameStatus < 0)
  {
    const std::uint32_t nativeError = api.statusToDosError != nullptr
                                        ? api.statusToDosError(renameStatus)
                                        : static_cast<std::uint32_t>(renameStatus);
    // Never retry a namespace collision through the absolute-path API.  The
    // fallback exists only for filesystems that reject an otherwise valid
    // parent-relative operation; retrying a semantic failure can move the
    // source before the caller receives an error and violates no-replace
    // publication/reset guarantees.
    const bool absoluteFallbackAllowed =
      api.statusToDosError != nullptr
      && (nativeError == ERROR_ACCESS_DENIED || nativeError == ERROR_SHARING_VIOLATION
          || nativeError == ERROR_INVALID_PARAMETER || nativeError == ERROR_NOT_SUPPORTED
          || nativeError == ERROR_INVALID_FUNCTION);
    if (!absoluteFallbackAllowed)
    {
      return std::unexpected(makeError(
        FileIdentityErrorCode::RenameFailed,
        FileIdentityOperation::RenameByHandle,
        destinationPath,
        api.statusToDosError != nullptr ? NativeErrorDomain::Win32 : NativeErrorDomain::NtStatus,
        nativeError));
    }
    // Some Windows filesystems reject the parent-relative NT rename while a
    // compatible directory handle is retained, even though an absolute
    // handle-bound FileRenameInfo operation is safe. Retry that operation on
    // the same already-authorized file handle without replacement.
    const std::wstring absoluteDestination = destination.native();
    const std::size_t absoluteBytes = absoluteDestination.size() * sizeof(wchar_t);
    std::vector<std::byte> absoluteRenameBuffer(
      offsetof(FILE_RENAME_INFO, FileName) + absoluteBytes);
    auto* absoluteRename =
      reinterpret_cast<FILE_RENAME_INFO*>(absoluteRenameBuffer.data());
    absoluteRename->ReplaceIfExists = FALSE;
    absoluteRename->RootDirectory = nullptr;
    absoluteRename->FileNameLength = static_cast<DWORD>(absoluteBytes);
    std::memcpy(absoluteRename->FileName, absoluteDestination.data(), absoluteBytes);
    if (SetFileInformationByHandle(
          windowsHandle(openedFile.handle),
          FileRenameInfo,
          absoluteRename,
          static_cast<DWORD>(absoluteRenameBuffer.size())) != FALSE)
    {
      renameStatus = 0;
    }
    else
    {
      return std::unexpected(makeError(
      FileIdentityErrorCode::RenameFailed,
      FileIdentityOperation::RenameByHandle,
      destinationPath,
      api.statusToDosError != nullptr ? NativeErrorDomain::Win32 : NativeErrorDomain::NtStatus,
      nativeError));
    }
  }

  const auto postMutationError = [&](const FileIdentityError* cause = nullptr) {
    FileIdentityError error = makeError(
      FileIdentityErrorCode::PathChangedAfterMutation,
      FileIdentityOperation::RenameByHandle,
      destinationPath);
    if (cause != nullptr)
    {
      error.nativeErrorDomain = cause->nativeErrorDomain;
      error.nativeError = cause->nativeError;
      error.reparseTag = cause->reparseTag;
    }
    return error;
  };

  auto metadata = queryRequiredMetadata(openedFile.handle, destinationPath);
  if (!metadata)
  {
    const FileIdentityError cause = metadata.error();
    return std::unexpected(postMutationError(&cause));
  }
  auto finalPath = queryFinalPath(openedFile.handle, destinationPath);
  if (!finalPath)
  {
    const FileIdentityError cause = finalPath.error();
    return std::unexpected(postMutationError(&cause));
  }
  PhysicalFileIdentity renamedIdentity = identityFromMetadata(*metadata, std::move(*finalPath));
  if (!sameObjectAfterHandleRename(openedFile.identity, renamedIdentity))
  {
    return std::unexpected(postMutationError());
  }

  // The handle-relative rename can target a displaced directory if the
  // absolute destination parent is replaced after its preflight proof. Reopen
  // the complete requested locator after the mutation and require the same
  // content snapshot before reporting success.
  FileInspectionResult destinationBound = inspectPhysicalFile(destination);
  if (!destinationBound)
  {
    const FileIdentityError cause = destinationBound.error();
    return std::unexpected(postMutationError(&cause));
  }
  if (peakHandleObserver)
  {
    peakHandleObserver();
  }
  if (
    !sameContentSnapshot(renamedIdentity, destinationBound->identity)
    || renamedIdentity.source != destinationBound->identity.source)
  {
    return std::unexpected(postMutationError());
  }
  if (
    testingHooks != nullptr && testingHooks->destinationProofMatches
    && !testingHooks->destinationProofMatches())
  {
    return std::unexpected(postMutationError());
  }
  return InspectedFile{
    std::move(openedFile.handle),
    std::move(openedFile.ancestorHandles),
    std::move(openedFile.ancestorIdentities),
    std::move(renamedIdentity),
    openedFile.contentLeaseMode};
#else
  static_cast<void>(openedFile);
  static_cast<void>(policy);
  static_cast<void>(testingHooks);
  static_cast<void>(peakHandleObserver);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::RenameByHandle,
      NativeErrorDomain::None,
      0U,
      destinationPath,
      std::nullopt});
#endif
}

PhysicalFileMutationResult removePhysicalFileByHandle(InspectedFile openedFile)
{
#ifdef _WIN32
  if (
    !openedFile.handle.valid() || openedFile.ancestorHandles.empty()
    || openedFile.ancestorIdentities.size() != openedFile.ancestorHandles.size())
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::OpenFailed,
      FileIdentityOperation::RemoveByHandle,
      openedFile.identity.finalNormalizedPath));
  }
  // The caller owns the exact object and an authorized parent handle.  A
  // pathname reopen here is both redundant and incorrect once a previous
  // handle-relative recovery step has deliberately moved the object.  Prove
  // that the retained handle still names the same, non-delete-pending object;
  // the parent identity is checked by the mutation itself.
  if (!refreshPhysicalFileHandle(openedFile))
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::RemoveByHandle,
      openedFile.identity.finalNormalizedPath));
  }
  const NativeApi& api = nativeApi();
  if (api.setInformationFile == nullptr)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::NativeApiUnavailable,
      FileIdentityOperation::RemoveByHandle,
      openedFile.identity.finalNormalizedPath));
  }

  FILE_DISPOSITION_INFO disposition{};
  disposition.DeleteFile = TRUE;
  IO_STATUS_BLOCK ioStatus{};
  const NTSTATUS status = api.setInformationFile(
    windowsHandle(openedFile.handle),
    &ioStatus,
    &disposition,
    sizeof(disposition),
    static_cast<FILE_INFORMATION_CLASS>(13));
  if (status < 0)
  {
    const std::uint32_t nativeError = api.statusToDosError != nullptr
                                        ? api.statusToDosError(status)
                                        : static_cast<std::uint32_t>(status);
    return std::unexpected(makeError(
      FileIdentityErrorCode::RemoveFailed,
      FileIdentityOperation::RemoveByHandle,
      openedFile.identity.finalNormalizedPath,
      api.statusToDosError != nullptr ? NativeErrorDomain::Win32 : NativeErrorDomain::NtStatus,
      nativeError));
  }
  return {};
#else
  static_cast<void>(openedFile);
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::RemoveByHandle,
      NativeErrorDomain::None,
      0U,
      openedFile.identity.finalNormalizedPath,
      std::nullopt});
#endif
}

ReparsePointResult detectReparsePoint(const std::filesystem::path& path)
{
#ifdef _WIN32
  auto opened = openAnchoredPath(path);
  if (!opened)
  {
    return std::unexpected(opened.error());
  }

  const auto finalPath = queryFinalPath(
    opened->target,
    opened->normalizedInputPath,
    isReparsePoint(opened->attributes.attributes)
      ? std::optional<ReparseTag>(opened->attributes.tag)
      : std::nullopt);
  if (!finalPath)
  {
    return std::unexpected(finalPath.error());
  }
  const auto secondAttributes = queryAttributes(opened->target, opened->normalizedInputPath);
  if (!secondAttributes)
  {
    return std::unexpected(secondAttributes.error());
  }
  if (*secondAttributes != opened->attributes)
  {
    return std::unexpected(makeError(
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::QueryAttributesAndTag,
      opened->normalizedInputPath,
      NativeErrorDomain::None,
      0U,
      secondAttributes->tag));
  }
  if (!isReparsePoint(opened->attributes.attributes))
  {
    return std::optional<ReparsePointInfo>{};
  }
  return std::optional<ReparsePointInfo>(
    ReparsePointInfo{*finalPath, opened->attributes.attributes, opened->attributes.tag});
#else
  return std::unexpected(
    FileIdentityError{
      FileIdentityErrorCode::UnsupportedPlatform,
      FileIdentityOperation::None,
      NativeErrorDomain::None,
      0U,
      path,
      std::nullopt});
#endif
}

}  // namespace dedup
