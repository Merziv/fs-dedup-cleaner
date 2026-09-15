#include "NativeDirectoryWalker.h"

#include "IntrinsicPathPolicy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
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
#include <windows.h>
#include <winternl.h>

#ifndef FIND_FIRST_EX_LARGE_FETCH
#define FIND_FIRST_EX_LARGE_FETCH 0x00000002
#endif
#endif

namespace dedup {

NativeDirectoryWorkDeque::NativeDirectoryWorkDeque(const std::size_t maxPendingDirectories)
  : m_maxPendingDirectories(maxPendingDirectories)
{}

bool NativeDirectoryWorkDeque::tryPushLocal(std::filesystem::path directory)
{
  const std::scoped_lock lock(m_mutex);
  if (m_directories.size() >= m_maxPendingDirectories)
  {
    return false;
  }
  m_directories.push_back(std::move(directory));
  return true;
}

std::optional<std::filesystem::path> NativeDirectoryWorkDeque::popLocal()
{
  const std::scoped_lock lock(m_mutex);
  if (m_directories.empty())
  {
    return std::nullopt;
  }
  std::filesystem::path directory = std::move(m_directories.back());
  m_directories.pop_back();
  return directory;
}

std::optional<std::filesystem::path> NativeDirectoryWorkDeque::trySteal()
{
  const std::scoped_lock lock(m_mutex);
  if (m_directories.empty())
  {
    return std::nullopt;
  }
  std::filesystem::path directory = std::move(m_directories.front());
  m_directories.pop_front();
  return directory;
}

std::size_t NativeDirectoryWorkDeque::size() const
{
  const std::scoped_lock lock(m_mutex);
  return m_directories.size();
}

bool NativeDirectoryWorkDeque::empty() const
{
  const std::scoped_lock lock(m_mutex);
  return m_directories.empty();
}

std::size_t NativeDirectoryWorkDeque::maxPendingDirectories() const noexcept
{
  return m_maxPendingDirectories;
}

namespace {

[[nodiscard]] bool
  cancellationRequested(const NativeDirectoryWalker::CancellationCallback& isCancelled)
{
  return isCancelled && isCancelled();
}

[[nodiscard]] bool yieldRequested(const NativeDirectoryWalker::YieldCallback& shouldYield)
{
  return shouldYield && shouldYield();
}

[[nodiscard]] NativeDirectoryWalkResult cancelledResult(NativeDirectoryWalkStatistics statistics)
{
  return NativeDirectoryWalkResult{
    NativeDirectoryWalkStatus::Cancelled, std::move(statistics), std::nullopt};
}

[[nodiscard]] NativeDirectoryWalkResult failedResult(
  NativeDirectoryWalkStatistics statistics,
  const NativeDirectoryWalkOperation operation,
  std::filesystem::path path,
  std::error_code errorCode)
{
  return NativeDirectoryWalkResult{
    NativeDirectoryWalkStatus::Failed,
    std::move(statistics),
    NativeDirectoryWalkError{operation, std::move(path), std::move(errorCode)}};
}

[[nodiscard]] bool directoryAdmission(
  const NativeDirectoryEntry& entry,
  const NativeDirectoryWalkOptions& options,
  NativeDirectoryWalkStatistics& statistics)
{
  if (!entry.isDirectory())
  {
    return true;
  }
  if (isIntrinsicProtectedRootFilesystemPath(entry.path))
  {
    ++statistics.intrinsicDirectoriesSkipped;
    return false;
  }
  if (options.directoryAdmissionCallback && !options.directoryAdmissionCallback(entry))
  {
    return false;
  }
  return true;
}

[[nodiscard]] bool protectedRootPath(const std::filesystem::path& path) noexcept
{
  return isIntrinsicProtectedRootFilesystemPath(path);
}

#ifdef _WIN32

constexpr std::uint64_t kFileTimeTicksPerSecond = 10'000'000ULL;
constexpr std::uint64_t kFileTimeUnixEpochOffset = 116'444'736'000'000'000ULL;

[[nodiscard]] std::error_code win32Error(const DWORD error)
{
  return {static_cast<int>(error), std::system_category()};
}

[[nodiscard]] std::uint64_t fileTimeTicks(const FILETIME& time) noexcept
{
  return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32U)
         | static_cast<std::uint64_t>(time.dwLowDateTime);
}

[[nodiscard]] NativeDirectoryTimestamp timestampFromFileTime(const FILETIME& time) noexcept
{
  const std::uint64_t ticks = fileTimeTicks(time);
  if (ticks == 0U)
  {
    return {};
  }

  if (ticks >= kFileTimeUnixEpochOffset)
  {
    const std::uint64_t sinceEpoch = ticks - kFileTimeUnixEpochOffset;
    return NativeDirectoryTimestamp{
      static_cast<std::int64_t>(sinceEpoch / kFileTimeTicksPerSecond),
      static_cast<std::uint32_t>((sinceEpoch % kFileTimeTicksPerSecond) * 100U)};
  }

  const std::uint64_t beforeEpoch = kFileTimeUnixEpochOffset - ticks;
  const std::uint64_t wholeSeconds = beforeEpoch / kFileTimeTicksPerSecond;
  const std::uint64_t remainingTicks = beforeEpoch % kFileTimeTicksPerSecond;
  if (remainingTicks == 0U)
  {
    return NativeDirectoryTimestamp{-static_cast<std::int64_t>(wholeSeconds), 0U};
  }
  return NativeDirectoryTimestamp{
    -static_cast<std::int64_t>(wholeSeconds + 1U),
    static_cast<std::uint32_t>(1'000'000'000ULL - remainingTicks * 100U)};
}

[[nodiscard]] bool
  startsWith(const std::wstring_view value, const std::wstring_view prefix) noexcept
{
  return value.size() >= prefix.size() && value.substr(0U, prefix.size()) == prefix;
}

[[nodiscard]] std::optional<std::filesystem::path>
  extendedAbsolutePath(const std::filesystem::path& input, std::error_code& error)
{
  std::wstring native = input.native();
  if (native.empty())
  {
    error = std::make_error_code(std::errc::invalid_argument);
    return std::nullopt;
  }
  std::ranges::replace(native, L'/', L'\\');

  if (startsWith(native, L"\\\\.\\"))
  {
    error = std::make_error_code(std::errc::invalid_argument);
    return std::nullopt;
  }
  if (startsWith(native, L"\\\\?\\"))
  {
    return std::filesystem::path(std::move(native));
  }

  DWORD required = GetFullPathNameW(native.c_str(), 0U, nullptr, nullptr);
  if (required == 0U)
  {
    error = win32Error(GetLastError());
    return std::nullopt;
  }

  std::wstring absolute(required, L'\0');
  DWORD written = GetFullPathNameW(native.c_str(), required, absolute.data(), nullptr);
  if (written == 0U)
  {
    error = win32Error(GetLastError());
    return std::nullopt;
  }
  if (written >= absolute.size())
  {
    absolute.assign(static_cast<std::size_t>(written) + 1U, L'\0');
    written = GetFullPathNameW(
      native.c_str(), static_cast<DWORD>(absolute.size()), absolute.data(), nullptr);
    if (written == 0U || written >= absolute.size())
    {
      error = written == 0U ? win32Error(GetLastError())
                            : std::make_error_code(std::errc::filename_too_long);
      return std::nullopt;
    }
  }
  absolute.resize(written);
  std::ranges::replace(absolute, L'/', L'\\');

  if (startsWith(absolute, L"\\\\"))
  {
    return std::filesystem::path(L"\\\\?\\UNC\\" + absolute.substr(2U));
  }
  if (absolute.size() >= 3U && absolute[1] == L':' && absolute[2] == L'\\')
  {
    return std::filesystem::path(L"\\\\?\\" + absolute);
  }

  error = std::make_error_code(std::errc::invalid_argument);
  return std::nullopt;
}

[[nodiscard]] std::filesystem::path
  appendComponent(const std::filesystem::path& directory, const std::wstring_view name)
{
  std::wstring path = directory.native();
  if (!path.empty() && path.back() != L'\\' && path.back() != L'/')
  {
    path.push_back(L'\\');
  }
  path.append(name);
  return std::filesystem::path(std::move(path));
}

class OwnedDirectoryHandle final
{
public:
  OwnedDirectoryHandle() = default;
  explicit OwnedDirectoryHandle(const HANDLE handle) noexcept : m_handle(handle)
  {}
  ~OwnedDirectoryHandle()
  {
    reset();
  }

  OwnedDirectoryHandle(const OwnedDirectoryHandle&) = delete;
  OwnedDirectoryHandle& operator=(const OwnedDirectoryHandle&) = delete;
  OwnedDirectoryHandle(OwnedDirectoryHandle&& other) noexcept
    : m_handle(std::exchange(other.m_handle, INVALID_HANDLE_VALUE))
  {}
  OwnedDirectoryHandle& operator=(OwnedDirectoryHandle&& other) noexcept
  {
    if (this != &other)
    {
      reset();
      m_handle = std::exchange(other.m_handle, INVALID_HANDLE_VALUE);
    }
    return *this;
  }

  [[nodiscard]] bool valid() const noexcept
  {
    return m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE;
  }
  [[nodiscard]] HANDLE get() const noexcept
  {
    return m_handle;
  }
  void reset() noexcept
  {
    if (valid())
    {
      static_cast<void>(CloseHandle(m_handle));
    }
    m_handle = INVALID_HANDLE_VALUE;
  }

private:
  HANDLE m_handle = INVALID_HANDLE_VALUE;
};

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

struct DirectoryNativeApi final
{
  NtCreateFileFunction createFile = nullptr;
  RtlNtStatusToDosErrorFunction statusToDosError = nullptr;
};

[[nodiscard]] const DirectoryNativeApi& directoryNativeApi() noexcept
{
  static const DirectoryNativeApi api = [] {
    DirectoryNativeApi loaded;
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

[[nodiscard]] std::error_code ntStatusError(const NTSTATUS status)
{
  const DirectoryNativeApi& api = directoryNativeApi();
  if (api.statusToDosError != nullptr)
  {
    return win32Error(api.statusToDosError(status));
  }
  return {static_cast<int>(status), std::system_category()};
}

[[nodiscard]] std::optional<OwnedDirectoryHandle>
  duplicateDirectoryHandle(const std::uintptr_t borrowedHandle, std::error_code& error)
{
  const HANDLE source = reinterpret_cast<HANDLE>(borrowedHandle);
  if (source == nullptr || source == INVALID_HANDLE_VALUE)
  {
    error = win32Error(ERROR_INVALID_HANDLE);
    return std::nullopt;
  }
  HANDLE duplicate = INVALID_HANDLE_VALUE;
  if (!DuplicateHandle(
        GetCurrentProcess(),
        source,
        GetCurrentProcess(),
        &duplicate,
        0U,
        FALSE,
        DUPLICATE_SAME_ACCESS))
  {
    error = win32Error(GetLastError());
    return std::nullopt;
  }
  return OwnedDirectoryHandle(duplicate);
}

enum class AuthorizedChildOpenStatus
{
  Opened,
  Missing,
  Inaccessible,
  ReparsePoint,
  IdentityChanged,
  Failed,
};

struct AuthorizedChildOpenResult final
{
  AuthorizedChildOpenStatus status = AuthorizedChildOpenStatus::Failed;
  OwnedDirectoryHandle handle;
  std::error_code error;
};

[[nodiscard]] bool isInaccessibleDirectoryError(const int error) noexcept
{
  return error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION
         || error == ERROR_LOCK_VIOLATION || error == ERROR_PRIVILEGE_NOT_HELD;
}

[[nodiscard]] AuthorizedChildOpenStatus childOpenStatusForError(const int error) noexcept
{
  if (
    error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_DELETE_PENDING)
  {
    return AuthorizedChildOpenStatus::Missing;
  }
  return isInaccessibleDirectoryError(error) ? AuthorizedChildOpenStatus::Inaccessible
                                             : AuthorizedChildOpenStatus::Failed;
}

[[nodiscard]] bool isInformationClassUnsupported(const std::error_code& error) noexcept
{
  return error.value() == ERROR_INVALID_FUNCTION || error.value() == ERROR_INVALID_PARAMETER
         || error.value() == ERROR_NOT_SUPPORTED || error.value() == ERROR_CALL_NOT_IMPLEMENTED
         || error.value() == ERROR_INVALID_LEVEL;
}

[[nodiscard]] bool isInformationClassUnsupported(const DWORD error) noexcept
{
  return isInformationClassUnsupported(win32Error(error));
}

[[nodiscard]] wchar_t asciiUpper(const wchar_t value) noexcept
{
  return value >= L'a' && value <= L'z' ? static_cast<wchar_t>(value - (L'a' - L'A')) : value;
}

[[nodiscard]] bool
  equalsAsciiToken(const std::wstring_view value, const std::wstring_view expectedUpper) noexcept
{
  if (value.size() != expectedUpper.size())
  {
    return false;
  }
  for (std::size_t index = 0U; index < value.size(); ++index)
  {
    if (asciiUpper(value[index]) != expectedUpper[index])
    {
      return false;
    }
  }
  return true;
}

[[nodiscard]] bool isReservedDosComponent(const std::wstring_view component) noexcept
{
  const std::size_t dot = component.find(L'.');
  const std::wstring_view base = component.substr(0U, dot);
  if (
    equalsAsciiToken(base, L"CON") || equalsAsciiToken(base, L"PRN")
    || equalsAsciiToken(base, L"AUX") || equalsAsciiToken(base, L"NUL")
    || equalsAsciiToken(base, L"CONIN$") || equalsAsciiToken(base, L"CONOUT$")
    || equalsAsciiToken(base, L"CLOCK$"))
  {
    return true;
  }
  if (
    base.size() != 4U
    || (!equalsAsciiToken(base.substr(0U, 3U), L"COM")
        && !equalsAsciiToken(base.substr(0U, 3U), L"LPT")))
  {
    return false;
  }
  const wchar_t suffix = base.back();
  return (suffix >= L'1' && suffix <= L'9') || suffix == L'\u00b9' || suffix == L'\u00b2'
         || suffix == L'\u00b3';
}

[[nodiscard]] bool isStrictRelativeComponent(const std::wstring_view component) noexcept
{
  if (
    component.empty() || component == L"." || component == L".."
    || component.size() > std::numeric_limits<USHORT>::max() / sizeof(wchar_t)
    || component.back() == L'.' || component.back() == L' ')
  {
    return false;
  }
  constexpr std::wstring_view kInvalidCharacters = L"<>:\"/\\|?*";
  for (std::size_t index = 0U; index < component.size(); ++index)
  {
    const wchar_t value = component[index];
    if (
      value == L'\0' || value < 0x20 || (value >= 0x7f && value <= 0x9f)
      || kInvalidCharacters.find(value) != std::wstring_view::npos)
    {
      return false;
    }
    if (value >= 0xd800 && value <= 0xdbff)
    {
      if (
        index + 1U >= component.size() || component[index + 1U] < 0xdc00
        || component[index + 1U] > 0xdfff)
      {
        return false;
      }
      ++index;
    }
    else if (value >= 0xdc00 && value <= 0xdfff)
    {
      return false;
    }
  }
  return !isReservedDosComponent(component);
}

[[nodiscard]] bool acceptedRelativeComponent(
  const std::wstring_view component, const NativeDirectoryWalkOptions& options)
{
  if (options.componentValidityOverrideForTesting)
  {
    const std::optional<bool> overridden =
      options.componentValidityOverrideForTesting(std::filesystem::path(component));
    if (overridden)
    {
      return *overridden;
    }
  }
  return isStrictRelativeComponent(component);
}

[[nodiscard]] bool queryVolumeCaseSensitiveLookup(
  const HANDLE directory,
  const NativeDirectoryWalkOptions& options,
  bool& supported,
  std::error_code& error)
{
  if (options.volumeCaseSensitiveLookupQueryOverride)
  {
    return options.volumeCaseSensitiveLookupQueryOverride(
      reinterpret_cast<std::uintptr_t>(directory), supported, error);
  }

  DWORD fileSystemFlags = 0U;
  if (!GetVolumeInformationByHandleW(
        directory, nullptr, 0U, nullptr, nullptr, &fileSystemFlags, nullptr, 0U))
  {
    error = win32Error(GetLastError());
    return false;
  }
  supported = (fileSystemFlags & FILE_CASE_SENSITIVE_SEARCH) != 0U;
  error.clear();
  return true;
}

[[nodiscard]] bool queryCaseSensitiveDirectory(
  const HANDLE directory,
  const NativeDirectoryWalkOptions& options,
  bool& enabled,
  std::error_code& error)
{
  struct CaseSensitiveDirectoryInfo
  {
    ULONG flags{};
  };
  constexpr FILE_INFO_BY_HANDLE_CLASS kCaseSensitiveInformation =
    static_cast<FILE_INFO_BY_HANDLE_CLASS>(23);
  constexpr ULONG kCaseSensitiveDirectoryFlag = 0x00000001U;
  CaseSensitiveDirectoryInfo information{};
  const bool queried =
    options.caseSensitivityQueryOverride
      ? options.caseSensitivityQueryOverride(
          reinterpret_cast<std::uintptr_t>(directory), enabled, error)
      : GetFileInformationByHandleEx(
          directory, kCaseSensitiveInformation, &information, sizeof(information))
          != FALSE;
  if (queried)
  {
    if (!options.caseSensitivityQueryOverride)
    {
      enabled = (information.flags & kCaseSensitiveDirectoryFlag) != 0U;
    }
    error.clear();
    return true;
  }
  if (!options.caseSensitivityQueryOverride)
  {
    error = win32Error(GetLastError());
  }
  if (!isInformationClassUnsupported(error))
  {
    return false;
  }

  const std::error_code informationError = error;
  bool volumeSupportsCaseSensitiveLookup = false;
  if (!queryVolumeCaseSensitiveLookup(directory, options, volumeSupportsCaseSensitiveLookup, error))
  {
    return false;
  }
  if (volumeSupportsCaseSensitiveLookup)
  {
    error = informationError;
    return false;
  }
  enabled = false;
  error.clear();
  return true;
}

[[nodiscard]] bool queryVolumeReparsePointSupport(
  const HANDLE handle,
  const NativeDirectoryWalkOptions& options,
  bool& supported,
  std::error_code& error)
{
  if (options.volumeReparsePointSupportQueryOverride)
  {
    return options.volumeReparsePointSupportQueryOverride(
      reinterpret_cast<std::uintptr_t>(handle), supported, error);
  }

  DWORD fileSystemFlags = 0U;
  if (!GetVolumeInformationByHandleW(
        handle, nullptr, 0U, nullptr, nullptr, &fileSystemFlags, nullptr, 0U))
  {
    error = win32Error(GetLastError());
    return false;
  }
  supported = (fileSystemFlags & FILE_SUPPORTS_REPARSE_POINTS) != 0U;
  error.clear();
  return true;
}

[[nodiscard]] bool legacyMetadataFallbackAllowed(
  const HANDLE handle,
  const NativeDirectoryWalkOptions& options,
  const DWORD informationError,
  std::error_code& error)
{
  if (!isInformationClassUnsupported(informationError))
  {
    error = win32Error(informationError);
    return false;
  }

  bool supportsReparsePoints = true;
  if (!queryVolumeReparsePointSupport(handle, options, supportsReparsePoints, error))
  {
    return false;
  }
  if (supportsReparsePoints)
  {
    error = win32Error(informationError);
    return false;
  }
  error.clear();
  return true;
}

struct SafeAttributeInfo final
{
  DWORD attributes = 0U;
  DWORD reparseTag = 0U;
};

[[nodiscard]] bool querySafeAttributes(
  const HANDLE handle,
  const NativeDirectoryWalkOptions& options,
  SafeAttributeInfo& result,
  std::error_code& error)
{
  FILE_ATTRIBUTE_TAG_INFO tagInfo{};
  const bool forceFailure = options.extendedMetadataErrorOverrideForTesting.has_value();
  if (
    !forceFailure
    && GetFileInformationByHandleEx(
      handle, FileAttributeTagInfo, &tagInfo, static_cast<DWORD>(sizeof(tagInfo))))
  {
    result.attributes = tagInfo.FileAttributes;
    result.reparseTag = tagInfo.ReparseTag;
    error.clear();
    return true;
  }

  const DWORD informationError =
    forceFailure ? static_cast<DWORD>(*options.extendedMetadataErrorOverrideForTesting)
                 : GetLastError();
  if (!legacyMetadataFallbackAllowed(handle, options, informationError, error))
  {
    return false;
  }

  BY_HANDLE_FILE_INFORMATION legacy{};
  if (!GetFileInformationByHandle(handle, &legacy))
  {
    error = win32Error(GetLastError());
    return false;
  }
  // A filesystem which cannot host reparse points cannot return a meaningful
  // reparse tag. Seeing the attribute despite the volume proof is an
  // inconsistent security boundary and must fail closed.
  if ((legacy.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U)
  {
    error = win32Error(ERROR_NOT_SUPPORTED);
    return false;
  }
  result.attributes = legacy.dwFileAttributes;
  result.reparseTag = 0U;
  error.clear();
  return true;
}

[[nodiscard]] bool querySafeIdentity(
  const HANDLE handle,
  const NativeDirectoryWalkOptions& options,
  NativeDirectoryIdentity& identity,
  std::error_code& error) noexcept
{
  FILE_ID_INFO information{};
  const bool forceFailure = options.extendedMetadataErrorOverrideForTesting.has_value();
  if (
    !forceFailure
    && GetFileInformationByHandleEx(
      handle, FileIdInfo, &information, static_cast<DWORD>(sizeof(information))))
  {
    identity.volumeSerial = information.VolumeSerialNumber;
    std::memcpy(identity.fileId.data(), information.FileId.Identifier, identity.fileId.size());
    identity.available = true;
    error.clear();
    return true;
  }

  const DWORD informationError =
    forceFailure ? static_cast<DWORD>(*options.extendedMetadataErrorOverrideForTesting)
                 : GetLastError();
  if (!legacyMetadataFallbackAllowed(handle, options, informationError, error))
  {
    return false;
  }

  BY_HANDLE_FILE_INFORMATION legacy{};
  if (!GetFileInformationByHandle(handle, &legacy))
  {
    error = win32Error(GetLastError());
    return false;
  }
  const std::uint64_t legacyFileId = (static_cast<std::uint64_t>(legacy.nFileIndexHigh) << 32U)
                                     | static_cast<std::uint64_t>(legacy.nFileIndexLow);
  identity = {};
  identity.volumeSerial = legacy.dwVolumeSerialNumber;
  std::memcpy(identity.fileId.data(), &legacyFileId, sizeof(legacyFileId));
  identity.available = true;
  error.clear();
  return true;
}

[[nodiscard]] AuthorizedChildOpenResult openAuthorizedChildDirectory(
  const HANDLE parent,
  const std::wstring_view childName,
  const std::filesystem::path& childPath,
  const NativeDirectoryWalkOptions& options)
{
  const DirectoryNativeApi& api = directoryNativeApi();
  if (api.createFile == nullptr || !acceptedRelativeComponent(childName, options))
  {
    return AuthorizedChildOpenResult{
      AuthorizedChildOpenStatus::Failed,
      {},
      win32Error(api.createFile == nullptr ? ERROR_CALL_NOT_IMPLEMENTED : ERROR_INVALID_NAME)};
  }
  if (options.childOpenErrorOverrideForTesting)
  {
    const std::optional<std::error_code> forcedError =
      options.childOpenErrorOverrideForTesting(reinterpret_cast<std::uintptr_t>(parent), childPath);
    if (forcedError)
    {
      return AuthorizedChildOpenResult{
        childOpenStatusForError(forcedError->value()), {}, *forcedError};
    }
  }

  UNICODE_STRING name{};
  name.Length = static_cast<USHORT>(childName.size() * sizeof(wchar_t));
  name.MaximumLength = name.Length;
  name.Buffer = const_cast<PWSTR>(childName.data());
  OBJECT_ATTRIBUTES attributes{};
  attributes.Length = sizeof(attributes);
  attributes.RootDirectory = parent;
  attributes.ObjectName = &name;

  bool usesCaseSensitiveNames = false;
  std::error_code caseSensitivityError;
  if (!queryCaseSensitiveDirectory(parent, options, usesCaseSensitiveNames, caseSensitivityError))
  {
    return AuthorizedChildOpenResult{AuthorizedChildOpenStatus::Failed, {}, caseSensitivityError};
  }
  attributes.Attributes = usesCaseSensitiveNames ? 0U : OBJ_CASE_INSENSITIVE;

  IO_STATUS_BLOCK ioStatus{};
  HANDLE rawHandle = INVALID_HANDLE_VALUE;
  const NTSTATUS status = api.createFile(
    &rawHandle,
    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE,
    &attributes,
    &ioStatus,
    nullptr,
    0U,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    FILE_OPEN,
    FILE_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT | FILE_OPEN_FOR_BACKUP_INTENT
      | FILE_SYNCHRONOUS_IO_NONALERT,
    nullptr,
    0U);
  if (status < 0 || rawHandle == nullptr || rawHandle == INVALID_HANDLE_VALUE)
  {
    if (rawHandle != nullptr && rawHandle != INVALID_HANDLE_VALUE)
    {
      static_cast<void>(CloseHandle(rawHandle));
    }
    const std::error_code error = ntStatusError(status);
    return AuthorizedChildOpenResult{childOpenStatusForError(error.value()), {}, error};
  }

  OwnedDirectoryHandle opened(rawHandle);
  SafeAttributeInfo tagInfo{};
  std::error_code attributeError;
  if (!querySafeAttributes(opened.get(), options, tagInfo, attributeError))
  {
    return AuthorizedChildOpenResult{AuthorizedChildOpenStatus::Failed, {}, attributeError};
  }
  if (rejectedReparsePoint(tagInfo.attributes, tagInfo.reparseTag, options.reparseAccess))
  {
    return AuthorizedChildOpenResult{AuthorizedChildOpenStatus::ReparsePoint, {}, {}};
  }
  if ((tagInfo.attributes & FILE_ATTRIBUTE_DIRECTORY) == 0U)
  {
    return AuthorizedChildOpenResult{
      AuthorizedChildOpenStatus::Failed, {}, win32Error(ERROR_DIRECTORY)};
  }
  static_cast<void>(childPath);
  return AuthorizedChildOpenResult{AuthorizedChildOpenStatus::Opened, std::move(opened), {}};
}

[[nodiscard]] NativeDirectoryTimestamp timestampFromLargeInteger(const LARGE_INTEGER value) noexcept
{
  FILETIME time{};
  time.dwLowDateTime = value.LowPart;
  time.dwHighDateTime = static_cast<DWORD>(value.HighPart);
  return timestampFromFileTime(time);
}

enum class AuthorizedCursorAdvance
{
  Entry,
  SkippedInvalidName,
  End,
  Error,
};

class AuthorizedDirectoryCursor final
{
public:
  AuthorizedDirectoryCursor(
    OwnedDirectoryHandle handle,
    std::filesystem::path lexicalDirectory,
    std::filesystem::path relativeDirectory,
    const NativeDirectoryWalkOptions& options)
    : m_handle(std::move(handle))
    , m_lexicalDirectory(std::move(lexicalDirectory))
    , m_relativeDirectory(std::move(relativeDirectory))
    , m_buffer(std::make_unique<DirectoryBuffer>())
    , m_options(options)
  {}

  [[nodiscard]] AuthorizedCursorAdvance next(NativeDirectoryEntry& entry, std::error_code& error)
  {
    while (true)
    {
      if (m_needsFetch)
      {
        if (!m_legacyDirectoryInformation)
        {
          const bool forceFailure = m_options.extendedDirectoryErrorOverrideForTesting.has_value();
          const FILE_INFO_BY_HANDLE_CLASS informationClass =
            m_firstFetch ? FileIdExtdDirectoryRestartInfo : FileIdExtdDirectoryInfo;
          if (
            !forceFailure
            && GetFileInformationByHandleEx(
              m_handle.get(),
              informationClass,
              m_buffer->bytes.data(),
              static_cast<DWORD>(m_buffer->bytes.size())))
          {
            m_firstFetch = false;
            m_needsFetch = false;
            m_offset = 0U;
          }
          else
          {
            const DWORD nativeError =
              forceFailure ? static_cast<DWORD>(*m_options.extendedDirectoryErrorOverrideForTesting)
                           : GetLastError();
            if (nativeError == ERROR_NO_MORE_FILES)
            {
              return AuthorizedCursorAdvance::End;
            }
            // An information-class capability is stable for an open volume.
            // Switching record layouts after consuming entries would either
            // duplicate or omit a portion of the directory, so compatibility
            // fallback is valid only on the initial restart query.
            if (!m_firstFetch)
            {
              error = win32Error(nativeError);
              return AuthorizedCursorAdvance::Error;
            }
            if (!legacyMetadataFallbackAllowed(m_handle.get(), m_options, nativeError, error))
            {
              return AuthorizedCursorAdvance::Error;
            }
            m_legacyDirectoryInformation = true;
          }
        }
        if (m_legacyDirectoryInformation && m_needsFetch)
        {
          const FILE_INFO_BY_HANDLE_CLASS informationClass =
            m_firstFetch ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo;
          if (!GetFileInformationByHandleEx(
                m_handle.get(),
                informationClass,
                m_buffer->bytes.data(),
                static_cast<DWORD>(m_buffer->bytes.size())))
          {
            const DWORD nativeError = GetLastError();
            if (nativeError == ERROR_NO_MORE_FILES)
            {
              return AuthorizedCursorAdvance::End;
            }
            error = win32Error(nativeError);
            return AuthorizedCursorAdvance::Error;
          }
          m_firstFetch = false;
          m_needsFetch = false;
          m_offset = 0U;
        }
      }

      const std::size_t recordHeader = m_legacyDirectoryInformation
                                         ? offsetof(FILE_ID_BOTH_DIR_INFO, FileName)
                                         : offsetof(FILE_ID_EXTD_DIR_INFO, FileName);
      const std::size_t recordAlignment = m_legacyDirectoryInformation
                                            ? alignof(FILE_ID_BOTH_DIR_INFO)
                                            : alignof(FILE_ID_EXTD_DIR_INFO);
      const auto recordAddress =
        reinterpret_cast<std::uintptr_t>(m_buffer->bytes.data() + m_offset);
      if (m_offset + recordHeader > m_buffer->bytes.size() || recordAddress % recordAlignment != 0U)
      {
        error = win32Error(ERROR_INVALID_DATA);
        return AuthorizedCursorAdvance::Error;
      }

      DWORD nextEntryOffset = 0U;
      DWORD fileAttributes = 0U;
      DWORD reparseTag = 0U;
      LARGE_INTEGER endOfFile{};
      LARGE_INTEGER creationTime{};
      LARGE_INTEGER lastAccessTime{};
      LARGE_INTEGER lastWriteTime{};
      std::size_t nameBytes = 0U;
      const wchar_t* fileName = nullptr;
      std::array<std::byte, 16> fileId{};
      if (m_legacyDirectoryInformation)
      {
        const auto* native =
          reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(m_buffer->bytes.data() + m_offset);
        nextEntryOffset = native->NextEntryOffset;
        fileAttributes = native->FileAttributes;
        endOfFile = native->EndOfFile;
        creationTime = native->CreationTime;
        lastAccessTime = native->LastAccessTime;
        lastWriteTime = native->LastWriteTime;
        nameBytes = native->FileNameLength;
        fileName = native->FileName;
        const std::uint64_t legacyFileId = static_cast<std::uint64_t>(native->FileId.QuadPart);
        std::memcpy(fileId.data(), &legacyFileId, sizeof(legacyFileId));
      }
      else
      {
        const auto* native =
          reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*>(m_buffer->bytes.data() + m_offset);
        nextEntryOffset = native->NextEntryOffset;
        fileAttributes = native->FileAttributes;
        reparseTag = native->ReparsePointTag;
        endOfFile = native->EndOfFile;
        creationTime = native->CreationTime;
        lastAccessTime = native->LastAccessTime;
        lastWriteTime = native->LastWriteTime;
        nameBytes = native->FileNameLength;
        fileName = native->FileName;
        std::memcpy(fileId.data(), native->FileId.Identifier, fileId.size());
      }
      if (
        nameBytes == 0U || nameBytes % sizeof(wchar_t) != 0U
        || nameBytes > m_buffer->bytes.size() - m_offset - recordHeader)
      {
        error = win32Error(ERROR_INVALID_DATA);
        return AuthorizedCursorAdvance::Error;
      }
      const std::wstring_view name(fileName, nameBytes / sizeof(wchar_t));
      if (nextEntryOffset == 0U)
      {
        m_needsFetch = true;
      }
      else
      {
        if (
          nextEntryOffset < recordHeader + nameBytes || nextEntryOffset % recordAlignment != 0U
          || nextEntryOffset > m_buffer->bytes.size() - m_offset)
        {
          error = win32Error(ERROR_INVALID_DATA);
          return AuthorizedCursorAdvance::Error;
        }
        m_offset += nextEntryOffset;
      }
      if (name == L"." || name == L"..")
      {
        continue;
      }
      if (!acceptedRelativeComponent(name, m_options))
      {
        error.clear();
        return AuthorizedCursorAdvance::SkippedInvalidName;
      }

      const std::filesystem::path relativePath =
        m_relativeDirectory.empty() ? std::filesystem::path(name)
                                    : m_relativeDirectory / std::filesystem::path(name);
      entry = NativeDirectoryEntry{
        appendComponent(m_lexicalDirectory, name),
        std::filesystem::path(name),
        relativePath,
        fileAttributes,
        endOfFile.QuadPart < 0 ? 0U : static_cast<std::uint64_t>(endOfFile.QuadPart),
        timestampFromLargeInteger(creationTime),
        timestampFromLargeInteger(lastAccessTime),
        timestampFromLargeInteger(lastWriteTime)};
      entry.reparseTag = reparseTag;
      entry.identity.fileId = fileId;
      entry.identity.available = true;
      return AuthorizedCursorAdvance::Entry;
    }
  }

  [[nodiscard]] HANDLE handle() const noexcept
  {
    return m_handle.get();
  }

  [[nodiscard]] bool
    queryIdentity(NativeDirectoryIdentity& identity, std::error_code& error) const noexcept
  {
    return querySafeIdentity(m_handle.get(), m_options, identity, error);
  }

private:
  struct alignas(std::max_align_t) DirectoryBuffer final
  {
    std::array<std::byte, 64U * 1024U> bytes{};
  };

  OwnedDirectoryHandle m_handle;
  std::filesystem::path m_lexicalDirectory;
  std::filesystem::path m_relativeDirectory;
  std::unique_ptr<DirectoryBuffer> m_buffer;
  const NativeDirectoryWalkOptions& m_options;
  std::size_t m_offset = 0U;
  bool m_firstFetch = true;
  bool m_needsFetch = true;
  bool m_legacyDirectoryInformation = false;
};

[[nodiscard]] std::wstring searchPattern(const std::filesystem::path& directory)
{
  std::wstring pattern = directory.native();
  if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/')
  {
    pattern.push_back(L'\\');
  }
  pattern.push_back(L'*');
  return pattern;
}

[[nodiscard]] bool isDotEntry(const wchar_t* name) noexcept
{
  return name[0] == L'.' && (name[1] == L'\0' || (name[1] == L'.' && name[2] == L'\0'));
}

[[nodiscard]] bool isMissingError(const DWORD error) noexcept
{
  return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

[[nodiscard]] bool isEmptyFindError(const DWORD error) noexcept
{
  return error == ERROR_FILE_NOT_FOUND || error == ERROR_NO_MORE_FILES;
}

[[nodiscard]] bool isLargeFetchUnsupported(const DWORD error) noexcept
{
  return error == ERROR_INVALID_FUNCTION || error == ERROR_INVALID_PARAMETER
         || error == ERROR_NOT_SUPPORTED || error == ERROR_CALL_NOT_IMPLEMENTED;
}

enum class CursorAdvance
{
  Entry,
  End,
  Error,
};

class Win32DirectoryCursor final
{
public:
  Win32DirectoryCursor() = default;

  explicit Win32DirectoryCursor(std::filesystem::path directory) : m_directory(std::move(directory))
  {}

  Win32DirectoryCursor(
    std::filesystem::path directory, const HANDLE handle, const WIN32_FIND_DATAW& firstData)
    : m_directory(std::move(directory))
    , m_handle(handle)
    , m_firstData(firstData)
    , m_firstReady(true)
    , m_exhausted(false)
  {}

  ~Win32DirectoryCursor()
  {
    close();
  }

  Win32DirectoryCursor(const Win32DirectoryCursor&) = delete;
  Win32DirectoryCursor& operator=(const Win32DirectoryCursor&) = delete;

  Win32DirectoryCursor(Win32DirectoryCursor&& other) noexcept
    : m_directory(std::move(other.m_directory))
    , m_handle(std::exchange(other.m_handle, INVALID_HANDLE_VALUE))
    , m_firstData(other.m_firstData)
    , m_firstReady(std::exchange(other.m_firstReady, false))
    , m_exhausted(std::exchange(other.m_exhausted, true))
  {}

  Win32DirectoryCursor& operator=(Win32DirectoryCursor&& other) noexcept
  {
    if (this == &other)
    {
      return *this;
    }
    close();
    m_directory = std::move(other.m_directory);
    m_handle = std::exchange(other.m_handle, INVALID_HANDLE_VALUE);
    m_firstData = other.m_firstData;
    m_firstReady = std::exchange(other.m_firstReady, false);
    m_exhausted = std::exchange(other.m_exhausted, true);
    return *this;
  }

  [[nodiscard]] const std::filesystem::path& directory() const noexcept
  {
    return m_directory;
  }

  [[nodiscard]] CursorAdvance next(WIN32_FIND_DATAW& data, DWORD& error)
  {
    if (m_exhausted)
    {
      return CursorAdvance::End;
    }
    if (m_firstReady)
    {
      m_firstReady = false;
      data = m_firstData;
      return CursorAdvance::Entry;
    }
    if (FindNextFileW(m_handle, &data) != FALSE)
    {
      return CursorAdvance::Entry;
    }

    error = GetLastError();
    close();
    m_exhausted = true;
    return error == ERROR_NO_MORE_FILES ? CursorAdvance::End : CursorAdvance::Error;
  }

private:
  void close() noexcept
  {
    if (m_handle != INVALID_HANDLE_VALUE)
    {
      static_cast<void>(FindClose(m_handle));
      m_handle = INVALID_HANDLE_VALUE;
    }
  }

  std::filesystem::path m_directory;
  HANDLE m_handle = INVALID_HANDLE_VALUE;
  WIN32_FIND_DATAW m_firstData{};
  bool m_firstReady = false;
  bool m_exhausted = true;
};

enum class LargeFetchSupport
{
  Unknown,
  Supported,
  Unsupported,
};

enum class OpenDirectoryStatus
{
  Opened,
  Skipped,
  Failed,
};

struct OpenWin32DirectoryResult final
{
  OpenDirectoryStatus status = OpenDirectoryStatus::Failed;
  std::optional<Win32DirectoryCursor> cursor;
  std::optional<NativeDirectoryWalkError> error;
};

[[nodiscard]] HANDLE
  findWithoutLargeFetch(const std::wstring& pattern, WIN32_FIND_DATAW& data, DWORD& error)
{
  HANDLE handle =
    FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0U);
  if (handle != INVALID_HANDLE_VALUE)
  {
    return handle;
  }

  error = GetLastError();
  if (error != ERROR_INVALID_PARAMETER)
  {
    return INVALID_HANDLE_VALUE;
  }

  handle = FindFirstFileExW(
    pattern.c_str(), FindExInfoStandard, &data, FindExSearchNameMatch, nullptr, 0U);
  if (handle == INVALID_HANDLE_VALUE)
  {
    error = GetLastError();
  }
  return handle;
}

[[nodiscard]] OpenWin32DirectoryResult openWin32Directory(
  const std::filesystem::path& directory,
  const bool isRoot,
  LargeFetchSupport& largeFetchSupport,
  NativeDirectoryWalkStatistics& statistics)
{
  const DWORD attributes = GetFileAttributesW(directory.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES)
  {
    const DWORD error = GetLastError();
    if (!isRoot && isMissingError(error))
    {
      return OpenWin32DirectoryResult{OpenDirectoryStatus::Skipped, std::nullopt, std::nullopt};
    }
    return OpenWin32DirectoryResult{
      OpenDirectoryStatus::Failed,
      std::nullopt,
      NativeDirectoryWalkError{
        isRoot ? NativeDirectoryWalkOperation::InspectRoot
               : NativeDirectoryWalkOperation::OpenDirectory,
        directory,
        win32Error(error)}};
  }
  if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U)
  {
    if (!isRoot)
    {
      ++statistics.reparseDirectoriesSkipped;
      return OpenWin32DirectoryResult{OpenDirectoryStatus::Skipped, std::nullopt, std::nullopt};
    }
    return OpenWin32DirectoryResult{
      OpenDirectoryStatus::Failed,
      std::nullopt,
      NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::InspectRoot,
        directory,
        std::make_error_code(std::errc::too_many_symbolic_link_levels)}};
  }
  if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0U)
  {
    if (!isRoot)
    {
      return OpenWin32DirectoryResult{OpenDirectoryStatus::Skipped, std::nullopt, std::nullopt};
    }
    return OpenWin32DirectoryResult{
      OpenDirectoryStatus::Failed,
      std::nullopt,
      NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::InspectRoot,
        directory,
        std::make_error_code(std::errc::not_a_directory)}};
  }

  const std::wstring pattern = searchPattern(directory);
  WIN32_FIND_DATAW firstData{};
  DWORD error = ERROR_SUCCESS;
  HANDLE handle = INVALID_HANDLE_VALUE;

  if (largeFetchSupport != LargeFetchSupport::Unsupported)
  {
    statistics.largeFetchAttempted = true;
    handle = FindFirstFileExW(
      pattern.c_str(),
      FindExInfoBasic,
      &firstData,
      FindExSearchNameMatch,
      nullptr,
      FIND_FIRST_EX_LARGE_FETCH);
    if (handle != INVALID_HANDLE_VALUE)
    {
      largeFetchSupport = LargeFetchSupport::Supported;
      statistics.largeFetchUsed = true;
    }
    else
    {
      error = GetLastError();
      if (isLargeFetchUnsupported(error))
      {
        largeFetchSupport = LargeFetchSupport::Unsupported;
        statistics.largeFetchFallbackUsed = true;
        handle = findWithoutLargeFetch(pattern, firstData, error);
      }
    }
  }
  else
  {
    handle = findWithoutLargeFetch(pattern, firstData, error);
  }

  if (handle == INVALID_HANDLE_VALUE)
  {
    if (isEmptyFindError(error))
    {
      ++statistics.directoriesOpened;
      return OpenWin32DirectoryResult{
        OpenDirectoryStatus::Opened, Win32DirectoryCursor(directory), std::nullopt};
    }
    if (!isRoot && isMissingError(error))
    {
      return OpenWin32DirectoryResult{OpenDirectoryStatus::Skipped, std::nullopt, std::nullopt};
    }
    return OpenWin32DirectoryResult{
      OpenDirectoryStatus::Failed,
      std::nullopt,
      NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::OpenDirectory, directory, win32Error(error)}};
  }

  ++statistics.directoriesOpened;
  return OpenWin32DirectoryResult{
    OpenDirectoryStatus::Opened, Win32DirectoryCursor(directory, handle, firstData), std::nullopt};
}

[[nodiscard]] NativeDirectoryEntry
  entryFromFindData(const std::filesystem::path& directory, const WIN32_FIND_DATAW& data)
{
  const std::wstring_view name(data.cFileName);
  return NativeDirectoryEntry{
    appendComponent(directory, name),
    std::filesystem::path(name),
    {},
    data.dwFileAttributes,
    (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32U)
      | static_cast<std::uint64_t>(data.nFileSizeLow),
    timestampFromFileTime(data.ftCreationTime),
    timestampFromFileTime(data.ftLastAccessTime),
    timestampFromFileTime(data.ftLastWriteTime), {}, {},
    (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U ? data.dwReserved0 : 0U};
}

struct ParallelDirectoryWork final
{
  std::filesystem::path path;
  bool isRoot = false;
};

void mergeStatistics(
  NativeDirectoryWalkStatistics& destination, const NativeDirectoryWalkStatistics& source)
{
  destination.entriesVisited += source.entriesVisited;
  destination.directoriesOpened += source.directoriesOpened;
  destination.reparseDirectoriesSkipped += source.reparseDirectoriesSkipped;
  destination.intrinsicDirectoriesSkipped += source.intrinsicDirectoriesSkipped;
  destination.inlineDirectoryFallbacks += source.inlineDirectoryFallbacks;
  destination.spilledDirectories += source.spilledDirectories;
  destination.peakSpilledDirectories =
    std::max(destination.peakSpilledDirectories, source.peakSpilledDirectories);
  destination.frontierSpoolPeakBytes =
    std::max(destination.frontierSpoolPeakBytes, source.frontierSpoolPeakBytes);
  destination.peakPendingDirectories =
    std::max(destination.peakPendingDirectories, source.peakPendingDirectories);
  destination.peakPendingDirectoryBytes =
    std::max(destination.peakPendingDirectoryBytes, source.peakPendingDirectoryBytes);
  destination.largeFetchAttempted = destination.largeFetchAttempted || source.largeFetchAttempted;
  destination.largeFetchUsed = destination.largeFetchUsed || source.largeFetchUsed;
  destination.largeFetchFallbackUsed =
    destination.largeFetchFallbackUsed || source.largeFetchFallbackUsed;
}

[[nodiscard]] NativeDirectoryWalkResult walkWindowsParallel(
  const std::filesystem::path& normalizedRoot,
  const NativeDirectoryWalker::EntryCallback& onEntry,
  const NativeDirectoryWalker::CancellationCallback& isCancelled,
  const NativeDirectoryWalkOptions& options,
  const NativeDirectoryWalker::DescendCallback& shouldDescend)
{
  struct SharedState final
  {
    std::mutex mutex;
    std::condition_variable condition;
    std::deque<ParallelDirectoryWork> pending;
    std::size_t activeWorkers = 0;
    std::size_t peakPendingDirectories = 0;
    std::atomic_bool stopRequested = false;
    bool stopping = false;
    bool cancelled = false;
    std::optional<NativeDirectoryWalkError> error;
    NativeDirectoryWalkStatistics statistics;
  } shared;

  shared.pending.push_back(ParallelDirectoryWork{normalizedRoot, true});
  const std::size_t workerCount = std::clamp<std::size_t>(options.workerCount, 1U, 8U);
  const std::size_t queueCapacity = options.maxPendingDirectories;

  auto worker = [&]() {
    LargeFetchSupport largeFetchSupport = LargeFetchSupport::Unknown;
    NativeDirectoryWalkStatistics localStatistics;

    while (true)
    {
      ParallelDirectoryWork work;
      {
        std::unique_lock lock(shared.mutex);
        shared.condition.wait(lock, [&]() {
          return shared.stopRequested.load() || shared.stopping || !shared.pending.empty()
                 || (shared.pending.empty() && shared.activeWorkers == 0U);
        });
        if (shared.stopRequested.load() || shared.stopping)
        {
          break;
        }
        if (shared.pending.empty())
        {
          shared.stopping = true;
          shared.condition.notify_all();
          break;
        }
        work = std::move(shared.pending.back());
        shared.pending.pop_back();
        ++shared.activeWorkers;
      }

      std::optional<NativeDirectoryWalkError> workError;
      bool workCancelled = false;
      if (!work.isRoot && protectedRootPath(work.path))
      {
        ++localStatistics.intrinsicDirectoriesSkipped;
        const std::scoped_lock lock(shared.mutex);
        mergeStatistics(shared.statistics, localStatistics);
        localStatistics = {};
        if (shared.activeWorkers > 0U)
        {
          --shared.activeWorkers;
        }
        if (shared.pending.empty() && shared.activeWorkers == 0U)
        {
          shared.stopping = true;
        }
        shared.condition.notify_all();
        continue;
      }
      auto opened = openWin32Directory(work.path, work.isRoot, largeFetchSupport, localStatistics);
      std::optional<Win32DirectoryCursor> current;
      if (opened.status == OpenDirectoryStatus::Failed)
      {
        workError = std::move(opened.error);
      }
      else if (opened.status == OpenDirectoryStatus::Opened)
      {
        current.emplace(std::move(*opened.cursor));
      }
      std::vector<Win32DirectoryCursor> suspendedCursors;

      while (current && !workError.has_value())
      {
        if (shared.stopRequested.load() || cancellationRequested(isCancelled))
        {
          workCancelled = true;
          break;
        }

        WIN32_FIND_DATAW data{};
        DWORD readError = ERROR_SUCCESS;
        const CursorAdvance advance = current->next(data, readError);
        if (advance == CursorAdvance::End)
        {
          current.reset();
          if (!suspendedCursors.empty())
          {
            current.emplace(std::move(suspendedCursors.back()));
            suspendedCursors.pop_back();
          }
          continue;
        }
        if (advance == CursorAdvance::Error)
        {
          workError = NativeDirectoryWalkError{
            NativeDirectoryWalkOperation::ReadDirectory,
            current->directory(),
            win32Error(readError)};
          break;
        }
        if (isDotEntry(data.cFileName))
        {
          continue;
        }

        NativeDirectoryEntry entry = entryFromFindData(current->directory(), data);
        ++localStatistics.entriesVisited;
        if (entry.isDirectory() && !directoryAdmission(entry, options, localStatistics))
        {
          continue;
        }
        if (onEntry)
        {
          onEntry(entry);
        }
        if (cancellationRequested(isCancelled))
        {
          workCancelled = true;
          break;
        }
        if (!entry.isDirectory())
        {
          continue;
        }
        if (rejectedReparsePoint(entry.attributes, entry.reparseTag, options.reparseAccess))
        {
          ++localStatistics.reparseDirectoriesSkipped;
          continue;
        }
        if (shouldDescend && !shouldDescend(entry))
        {
          continue;
        }

        bool queued = false;
        {
          const std::scoped_lock lock(shared.mutex);
          if (
            !shared.stopRequested.load() && !shared.stopping
            && shared.pending.size() < queueCapacity)
          {
            shared.pending.push_back(ParallelDirectoryWork{entry.path, false});
            shared.peakPendingDirectories =
              std::max(shared.peakPendingDirectories, shared.pending.size());
            queued = true;
          }
        }
        if (queued)
        {
          shared.condition.notify_one();
          continue;
        }

        ++localStatistics.inlineDirectoryFallbacks;
        auto child = openWin32Directory(entry.path, false, largeFetchSupport, localStatistics);
        if (child.status == OpenDirectoryStatus::Failed)
        {
          workError = std::move(child.error);
          break;
        }
        if (child.status == OpenDirectoryStatus::Opened)
        {
          suspendedCursors.push_back(std::move(*current));
          current.emplace(std::move(*child.cursor));
        }
      }

      {
        const std::scoped_lock lock(shared.mutex);
        mergeStatistics(shared.statistics, localStatistics);
        localStatistics = {};
        if (shared.activeWorkers > 0U)
        {
          --shared.activeWorkers;
        }
        if (workError.has_value() && !shared.error.has_value())
        {
          shared.error = std::move(workError);
          shared.stopRequested.store(true);
          shared.stopping = true;
        }
        if (workCancelled)
        {
          shared.cancelled = true;
          shared.stopRequested.store(true);
          shared.stopping = true;
        }
        if (shared.pending.empty() && shared.activeWorkers == 0U)
        {
          shared.stopping = true;
        }
      }
      shared.condition.notify_all();
    }
  };

  std::vector<std::jthread> workers;
  workers.reserve(workerCount);
  for (std::size_t index = 0; index < workerCount; ++index)
  {
    workers.emplace_back(worker);
  }
  for (std::jthread& thread : workers)
  {
    thread.join();
  }

  shared.statistics.peakPendingDirectories =
    std::max(shared.statistics.peakPendingDirectories, shared.peakPendingDirectories);
  if (shared.error.has_value())
  {
    return NativeDirectoryWalkResult{
      NativeDirectoryWalkStatus::Failed, std::move(shared.statistics), std::move(shared.error)};
  }
  if (shared.cancelled || cancellationRequested(isCancelled))
  {
    return cancelledResult(std::move(shared.statistics));
  }
  return NativeDirectoryWalkResult{
    NativeDirectoryWalkStatus::Completed, std::move(shared.statistics), std::nullopt};
}

[[nodiscard]] NativeDirectoryWalkResult walkWindows(
  const std::filesystem::path& root,
  const NativeDirectoryWalker::EntryCallback& onEntry,
  const NativeDirectoryWalker::CancellationCallback& isCancelled,
  const NativeDirectoryWalkOptions& options,
  const NativeDirectoryWalker::DescendCallback& shouldDescend)
{
  NativeDirectoryWalkStatistics statistics;
  if (cancellationRequested(isCancelled))
  {
    return cancelledResult(std::move(statistics));
  }

  std::error_code normalizationError;
  auto normalizedRoot = extendedAbsolutePath(root, normalizationError);
  if (!normalizedRoot)
  {
    return failedResult(
      std::move(statistics), NativeDirectoryWalkOperation::NormalizeRoot, root, normalizationError);
  }

  if (protectedRootPath(*normalizedRoot))
  {
    return failedResult(
      std::move(statistics),
      NativeDirectoryWalkOperation::InspectRoot,
      *normalizedRoot,
      win32Error(ERROR_ACCESS_DENIED));
  }

  if (options.workerCount > 1U)
  {
    return walkWindowsParallel(*normalizedRoot, onEntry, isCancelled, options, shouldDescend);
  }

  LargeFetchSupport largeFetchSupport = LargeFetchSupport::Unknown;
  auto rootOpen = openWin32Directory(*normalizedRoot, true, largeFetchSupport, statistics);
  if (rootOpen.status == OpenDirectoryStatus::Failed)
  {
    return NativeDirectoryWalkResult{
      NativeDirectoryWalkStatus::Failed, std::move(statistics), std::move(rootOpen.error)};
  }

  NativeDirectoryWorkDeque pending(options.maxPendingDirectories);
  std::optional<Win32DirectoryCursor> current(std::move(*rootOpen.cursor));
  std::vector<Win32DirectoryCursor> suspendedCursors;

  while (true)
  {
    if (cancellationRequested(isCancelled))
    {
      return cancelledResult(std::move(statistics));
    }

    if (!current)
    {
      if (!suspendedCursors.empty())
      {
        current.emplace(std::move(suspendedCursors.back()));
        suspendedCursors.pop_back();
        continue;
      }

      auto nextDirectory = pending.popLocal();
      if (!nextDirectory)
      {
        break;
      }
      if (protectedRootPath(*nextDirectory))
      {
        ++statistics.intrinsicDirectoriesSkipped;
        continue;
      }
      auto opened = openWin32Directory(*nextDirectory, false, largeFetchSupport, statistics);
      if (opened.status == OpenDirectoryStatus::Failed)
      {
        return NativeDirectoryWalkResult{
          NativeDirectoryWalkStatus::Failed, std::move(statistics), std::move(opened.error)};
      }
      if (opened.status == OpenDirectoryStatus::Opened)
      {
        current.emplace(std::move(*opened.cursor));
      }
      continue;
    }

    WIN32_FIND_DATAW data{};
    DWORD readError = ERROR_SUCCESS;
    const CursorAdvance advance = current->next(data, readError);
    if (advance == CursorAdvance::End)
    {
      current.reset();
      continue;
    }
    if (advance == CursorAdvance::Error)
    {
      return failedResult(
        std::move(statistics),
        NativeDirectoryWalkOperation::ReadDirectory,
        current->directory(),
        win32Error(readError));
    }
    if (isDotEntry(data.cFileName))
    {
      continue;
    }
    if (cancellationRequested(isCancelled))
    {
      return cancelledResult(std::move(statistics));
    }

    NativeDirectoryEntry entry = entryFromFindData(current->directory(), data);
    ++statistics.entriesVisited;
    if (entry.isDirectory() && !directoryAdmission(entry, options, statistics))
    {
      continue;
    }
    if (onEntry)
    {
      onEntry(entry);
    }
    if (cancellationRequested(isCancelled))
    {
      return cancelledResult(std::move(statistics));
    }

    if (!entry.isDirectory())
    {
      continue;
    }
    if (rejectedReparsePoint(entry.attributes, entry.reparseTag, options.reparseAccess))
    {
      ++statistics.reparseDirectoriesSkipped;
      continue;
    }
    if (shouldDescend && !shouldDescend(entry))
    {
      continue;
    }

    if (pending.tryPushLocal(entry.path))
    {
      statistics.peakPendingDirectories =
        std::max(statistics.peakPendingDirectories, pending.size());
      continue;
    }

    ++statistics.inlineDirectoryFallbacks;
    auto opened = openWin32Directory(entry.path, false, largeFetchSupport, statistics);
    if (opened.status == OpenDirectoryStatus::Failed)
    {
      return NativeDirectoryWalkResult{
        NativeDirectoryWalkStatus::Failed, std::move(statistics), std::move(opened.error)};
    }
    if (opened.status == OpenDirectoryStatus::Opened)
    {
      suspendedCursors.push_back(std::move(*current));
      current.emplace(std::move(*opened.cursor));
    }
  }

  return NativeDirectoryWalkResult{
    NativeDirectoryWalkStatus::Completed, std::move(statistics), std::nullopt};
}

struct AuthorizedDirectoryWork final
{
  OwnedDirectoryHandle handle;
  std::filesystem::path lexicalPath;
  std::filesystem::path relativePath;
};

struct DeferredAuthorizedDirectoryWork final
{
  NativeDirectoryEntry entry;
};

template<typename Integer>
void appendLittleEndian(std::vector<std::byte>& destination, const Integer value)
{
  static_assert(std::is_integral_v<Integer>);
  using Unsigned = std::make_unsigned_t<Integer>;
  const Unsigned bits = static_cast<Unsigned>(value);
  for (std::size_t index = 0U; index < sizeof(Integer); ++index)
  {
    destination.push_back(
      static_cast<std::byte>((bits >> (index * 8U)) & static_cast<Unsigned>(0xffU)));
  }
}

template<typename Integer>
[[nodiscard]] bool
  readLittleEndian(const std::span<const std::byte> source, std::size_t& offset, Integer& value)
{
  static_assert(std::is_integral_v<Integer>);
  if (offset > source.size() || sizeof(Integer) > source.size() - offset)
  {
    return false;
  }
  using Unsigned = std::make_unsigned_t<Integer>;
  Unsigned bits = 0U;
  for (std::size_t index = 0U; index < sizeof(Integer); ++index)
  {
    bits |= static_cast<Unsigned>(std::to_integer<unsigned int>(source[offset + index]))
            << (index * 8U);
  }
  offset += sizeof(Integer);
  if constexpr (std::is_signed_v<Integer>)
  {
    value = std::bit_cast<Integer>(bits);
  }
  else
  {
    value = bits;
  }
  return true;
}

[[nodiscard]] std::uint32_t fnv1a32(const std::span<const std::byte> bytes) noexcept
{
  std::uint32_t checksum = 2'166'136'261U;
  for (const std::byte value : bytes)
  {
    checksum ^= std::to_integer<std::uint8_t>(value);
    checksum *= 16'777'619U;
  }
  return checksum;
}

class AuthorizedDirectoryFrontier final
{
  struct HotRecord final
  {
    DeferredAuthorizedDirectoryWork work;
    std::size_t bytes = 0U;
  };

public:
  struct Checkpoint final
  {
    std::size_t hotSize = 0U;
    std::size_t hotBytes = 0U;
    std::size_t coldSize = 0U;
    std::uint64_t coldBytes = 0U;
    std::uint64_t token = 0U;
  };

  AuthorizedDirectoryFrontier(
    const std::size_t hotCapacity,
    std::filesystem::path lexicalRoot,
    const NativeDirectoryWalkOptions& options)
    : m_hotCapacity(hotCapacity)
    , m_hotByteCapacity(options.maxPendingDirectoryBytes)
    , m_lexicalRoot(std::move(lexicalRoot))
    , m_options(options)
  {}

  AuthorizedDirectoryFrontier(const AuthorizedDirectoryFrontier&) = delete;
  AuthorizedDirectoryFrontier& operator=(const AuthorizedDirectoryFrontier&) = delete;

  [[nodiscard]] bool empty() const noexcept
  {
    return m_hot.empty() && m_coldSize == 0U;
  }

  [[nodiscard]] Checkpoint checkpoint() noexcept
  {
    m_checkpointActive = true;
    m_checkpointOriginalHotRemaining = m_hot.size();
    ++m_checkpointToken;
    if (m_checkpointToken == 0U)
    {
      ++m_checkpointToken;
    }
    return Checkpoint{m_hot.size(), m_hotBytes, m_coldSize, m_coldBytes, m_checkpointToken};
  }

  [[nodiscard]] bool push(DeferredAuthorizedDirectoryWork work, std::error_code& error)
  {
    const std::size_t workBytes = workMemoryBytes(work);
    const bool canFitInHot = m_hotCapacity != 0U && workBytes <= m_hotByteCapacity;
    while (
      !m_hot.empty()
      && (!canFitInHot || m_hot.size() >= m_hotCapacity || m_hotBytes > m_hotByteCapacity - workBytes))
    {
      const std::uint16_t frameFlags = m_checkpointActive && m_checkpointOriginalHotRemaining != 0U
                                         ? kFrameFlagCheckpointOriginal
                                         : 0U;
      if (!appendCold(m_hot.front().work, frameFlags, error))
      {
        return false;
      }
      m_hotBytes -= m_hot.front().bytes;
      m_hot.pop_front();
      if (frameFlags != 0U)
      {
        --m_checkpointOriginalHotRemaining;
      }
    }

    if (!canFitInHot)
    {
      return appendCold(work, 0U, error);
    }
    m_hot.push_back(HotRecord{std::move(work), workBytes});
    m_hotBytes += workBytes;
    m_peakHotSize = std::max(m_peakHotSize, m_hot.size());
    m_peakHotBytes = std::max(m_peakHotBytes, m_hotBytes);
    error.clear();
    return true;
  }

  [[nodiscard]] bool pop(DeferredAuthorizedDirectoryWork& work, std::error_code& error)
  {
    if (m_checkpointActive)
    {
      error = win32Error(ERROR_INVALID_STATE);
      return false;
    }
    if (!m_hot.empty())
    {
      work = std::move(m_hot.back().work);
      m_hotBytes -= m_hot.back().bytes;
      m_hot.pop_back();
      error.clear();
      return true;
    }
    if (m_coldSize == 0U)
    {
      error = win32Error(ERROR_NO_MORE_ITEMS);
      return false;
    }
    std::uint16_t ignoredFlags = 0U;
    return popCold(work, ignoredFlags, error);
  }

  [[nodiscard]] bool commit(const Checkpoint& target, std::error_code& error)
  {
    if (!m_checkpointActive || target.token != m_checkpointToken)
    {
      error = win32Error(ERROR_INVALID_STATE);
      return false;
    }
    m_checkpointActive = false;
    m_checkpointOriginalHotRemaining = 0U;
    error.clear();
    return true;
  }

  [[nodiscard]] bool rollback(const Checkpoint& target, std::error_code& error)
  {
    if (
      !m_checkpointActive || target.token != m_checkpointToken
      || m_checkpointOriginalHotRemaining > m_hot.size() || target.coldSize > m_coldSize
      || target.coldBytes > m_coldBytes)
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }
    while (m_hot.size() > m_checkpointOriginalHotRemaining)
    {
      m_hotBytes -= m_hot.back().bytes;
      m_hot.pop_back();
    }

    std::vector<HotRecord> displacedOriginals;
    displacedOriginals.reserve(target.hotSize - m_checkpointOriginalHotRemaining);
    while (m_coldBytes > target.coldBytes)
    {
      DeferredAuthorizedDirectoryWork displaced;
      std::uint16_t frameFlags = 0U;
      if (!popCold(displaced, frameFlags, error))
      {
        return false;
      }
      if ((frameFlags & kFrameFlagCheckpointOriginal) != 0U)
      {
        const std::size_t bytes = workMemoryBytes(displaced);
        displacedOriginals.push_back(HotRecord{std::move(displaced), bytes});
      }
    }
    if (m_coldBytes != target.coldBytes || m_coldSize != target.coldSize)
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }
    for (HotRecord& displaced : displacedOriginals)
    {
      m_hotBytes += displaced.bytes;
      m_hot.push_front(std::move(displaced));
    }
    if (m_hot.size() != target.hotSize || m_hotBytes != target.hotBytes)
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }
    m_checkpointActive = false;
    m_checkpointOriginalHotRemaining = 0U;
    error.clear();
    return true;
  }

  [[nodiscard]] std::size_t peakHotSize() const noexcept
  {
    return m_peakHotSize;
  }
  [[nodiscard]] std::uint64_t totalSpilled() const noexcept
  {
    return m_totalSpilled;
  }
  [[nodiscard]] std::size_t peakColdSize() const noexcept
  {
    return m_peakColdSize;
  }
  [[nodiscard]] std::uint64_t peakColdBytes() const noexcept
  {
    return m_peakColdBytes;
  }
  [[nodiscard]] std::uint64_t peakHotBytes() const noexcept
  {
    return m_peakHotBytes;
  }

private:
  static constexpr std::uint32_t kFrameMagic = 0x46534446U;  // "FSDF"
  static constexpr std::uint16_t kFrameVersion = 1U;
  static constexpr std::uint16_t kFrameFlagCheckpointOriginal = 0x0001U;
  static constexpr std::uint16_t kFrameAllowedFlags = kFrameFlagCheckpointOriginal;
  static constexpr std::size_t kMaximumPayloadBytes = 256U * 1024U;
  static constexpr std::size_t kFixedPayloadBytes =
    sizeof(std::uint32_t) * 10U + sizeof(std::uint64_t) * 5U + 32U;

  [[nodiscard]] static std::size_t
    workMemoryBytes(const DeferredAuthorizedDirectoryWork& work) noexcept
  {
    std::size_t total = sizeof(DeferredAuthorizedDirectoryWork);
    const auto addPath = [&](const std::filesystem::path& path) {
      const std::size_t codeUnits = path.native().size();
      if (codeUnits > (std::numeric_limits<std::size_t>::max() - total) / sizeof(wchar_t))
      {
        total = std::numeric_limits<std::size_t>::max();
      }
      else
      {
        total += codeUnits * sizeof(wchar_t);
      }
    };
    addPath(work.entry.path);
    addPath(work.entry.name);
    addPath(work.entry.relativePath);
    return total;
  }

  [[nodiscard]] bool appendCold(
    const DeferredAuthorizedDirectoryWork& work,
    const std::uint16_t frameFlags,
    std::error_code& error)
  {
    if ((frameFlags & ~kFrameAllowedFlags) != 0U)
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }
    std::vector<std::byte> payload;
    if (!serialize(work, payload, error))
    {
      return false;
    }
    if (!ensureColdFile(error))
    {
      return false;
    }

    constexpr std::size_t kHeaderBytes = 16U;
    constexpr std::size_t kFooterBytes = 8U;
    std::vector<std::byte> frame;
    frame.reserve(kHeaderBytes + payload.size() + kFooterBytes);
    appendLittleEndian(frame, kFrameMagic);
    appendLittleEndian(frame, kFrameVersion);
    appendLittleEndian(frame, frameFlags);
    appendLittleEndian(frame, static_cast<std::uint32_t>(payload.size()));
    appendLittleEndian(frame, fnv1a32(payload));
    frame.insert(frame.end(), payload.begin(), payload.end());
    appendLittleEndian(frame, static_cast<std::uint32_t>(payload.size()));
    appendLittleEndian(frame, kFrameMagic);

    if (
      frame.size() > m_options.maxFrontierSpoolBytes
      || m_coldBytes > m_options.maxFrontierSpoolBytes - frame.size())
    {
      error = win32Error(ERROR_DISK_FULL);
      return false;
    }
    if (
      frame.size() > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())
      || m_coldBytes
           > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) - frame.size())
    {
      error = win32Error(ERROR_ARITHMETIC_OVERFLOW);
      return false;
    }
    const std::uint64_t originalBytes = m_coldBytes;
    if (!writeExact(originalBytes, frame, error))
    {
      std::error_code ignored;
      static_cast<void>(truncate(originalBytes, ignored));
      return false;
    }
    m_coldBytes += frame.size();
    ++m_coldSize;
    ++m_totalSpilled;
    m_peakColdSize = std::max(m_peakColdSize, m_coldSize);
    m_peakColdBytes = std::max(m_peakColdBytes, m_coldBytes);
    error.clear();
    return true;
  }

  [[nodiscard]] bool serialize(
    const DeferredAuthorizedDirectoryWork& work,
    std::vector<std::byte>& payload,
    std::error_code& error) const
  {
    const NativeDirectoryEntry& entry = work.entry;
    if (
      entry.relativePath.empty() || entry.relativePath.has_root_name()
      || entry.relativePath.has_root_directory() || !entry.isDirectory()
      || rejectedReparsePoint(entry.attributes, entry.reparseTag, m_options.reparseAccess)
      || !entry.parentIdentity.available || !entry.identity.available)
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }

    std::vector<std::wstring> components;
    std::size_t encodedPathBytes = 0U;
    for (const std::filesystem::path& componentPath : entry.relativePath)
    {
      std::wstring component = componentPath.native();
      if (!acceptedRelativeComponent(component, m_options))
      {
        error = win32Error(ERROR_INVALID_NAME);
        return false;
      }
      if (
        component.size() > std::numeric_limits<std::uint32_t>::max()
        || encodedPathBytes > kMaximumPayloadBytes - sizeof(std::uint32_t)
        || component.size()
             > (kMaximumPayloadBytes - encodedPathBytes - sizeof(std::uint32_t)) / 2U)
      {
        error = win32Error(ERROR_FILENAME_EXCED_RANGE);
        return false;
      }
      encodedPathBytes += sizeof(std::uint32_t) + component.size() * 2U;
      components.push_back(std::move(component));
    }
    if (
      components.empty() || components.size() > std::numeric_limits<std::uint32_t>::max()
      || encodedPathBytes > kMaximumPayloadBytes - kFixedPayloadBytes)
    {
      error = win32Error(ERROR_FILENAME_EXCED_RANGE);
      return false;
    }

    payload.clear();
    payload.reserve(kFixedPayloadBytes + encodedPathBytes);
    appendLittleEndian(payload, static_cast<std::uint32_t>(components.size()));
    for (const std::wstring& component : components)
    {
      appendLittleEndian(payload, static_cast<std::uint32_t>(component.size()));
      for (const wchar_t codeUnit : component)
      {
        appendLittleEndian(payload, static_cast<std::uint16_t>(codeUnit));
      }
    }
    appendLittleEndian(payload, entry.attributes);
    appendLittleEndian(payload, entry.reparseTag);
    appendLittleEndian(payload, entry.size);
    appendTimestamp(payload, entry.creationTimeUtc);
    appendTimestamp(payload, entry.lastAccessTimeUtc);
    appendTimestamp(payload, entry.lastWriteTimeUtc);
    appendLittleEndian(payload, static_cast<std::uint32_t>(3U));
    appendIdentity(payload, entry.parentIdentity);
    appendIdentity(payload, entry.identity);
    if (payload.size() > kMaximumPayloadBytes)
    {
      error = win32Error(ERROR_FILENAME_EXCED_RANGE);
      return false;
    }
    error.clear();
    return true;
  }

  [[nodiscard]] bool deserialize(
    const std::span<const std::byte> payload,
    DeferredAuthorizedDirectoryWork& work,
    std::error_code& error) const
  {
    std::size_t offset = 0U;
    std::uint32_t componentCount = 0U;
    if (!readLittleEndian(payload, offset, componentCount) || componentCount == 0U)
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }

    std::filesystem::path relativePath;
    std::filesystem::path lexicalPath = m_lexicalRoot;
    std::filesystem::path name;
    for (std::uint32_t componentIndex = 0U; componentIndex < componentCount; ++componentIndex)
    {
      std::uint32_t codeUnitCount = 0U;
      if (
        !readLittleEndian(payload, offset, codeUnitCount) || codeUnitCount == 0U
        || codeUnitCount > (payload.size() - offset) / 2U)
      {
        error = win32Error(ERROR_INVALID_DATA);
        return false;
      }
      std::wstring component;
      component.reserve(codeUnitCount);
      for (std::uint32_t codeUnitIndex = 0U; codeUnitIndex < codeUnitCount; ++codeUnitIndex)
      {
        std::uint16_t codeUnit = 0U;
        if (!readLittleEndian(payload, offset, codeUnit))
        {
          error = win32Error(ERROR_INVALID_DATA);
          return false;
        }
        component.push_back(static_cast<wchar_t>(codeUnit));
      }
      if (!acceptedRelativeComponent(component, m_options))
      {
        error = win32Error(ERROR_INVALID_NAME);
        return false;
      }
      name = std::filesystem::path(component);
      relativePath /= name;
      lexicalPath = appendComponent(lexicalPath, component);
    }

    NativeDirectoryEntry entry;
    entry.path = std::move(lexicalPath);
    entry.name = std::move(name);
    entry.relativePath = std::move(relativePath);
    std::uint32_t flags = 0U;
    if (
      !readLittleEndian(payload, offset, entry.attributes)
      || !readLittleEndian(payload, offset, entry.reparseTag)
      || !readLittleEndian(payload, offset, entry.size)
      || !readTimestamp(payload, offset, entry.creationTimeUtc)
      || !readTimestamp(payload, offset, entry.lastAccessTimeUtc)
      || !readTimestamp(payload, offset, entry.lastWriteTimeUtc)
      || !readLittleEndian(payload, offset, flags) || flags != 3U
      || !readIdentity(payload, offset, entry.parentIdentity)
      || !readIdentity(payload, offset, entry.identity) || offset != payload.size()
      || !entry.isDirectory()
      || rejectedReparsePoint(entry.attributes, entry.reparseTag, m_options.reparseAccess))
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }
    work.entry = std::move(entry);
    error.clear();
    return true;
  }

  static void
    appendTimestamp(std::vector<std::byte>& payload, const NativeDirectoryTimestamp& timestamp)
  {
    appendLittleEndian(payload, timestamp.secondsSinceUnixEpoch);
    appendLittleEndian(payload, timestamp.nanoseconds);
  }

  [[nodiscard]] static bool readTimestamp(
    const std::span<const std::byte> payload,
    std::size_t& offset,
    NativeDirectoryTimestamp& timestamp)
  {
    return readLittleEndian(payload, offset, timestamp.secondsSinceUnixEpoch)
           && readLittleEndian(payload, offset, timestamp.nanoseconds)
           && timestamp.nanoseconds < 1'000'000'000U;
  }

  static void
    appendIdentity(std::vector<std::byte>& payload, const NativeDirectoryIdentity& identity)
  {
    appendLittleEndian(payload, identity.volumeSerial);
    payload.insert(payload.end(), identity.fileId.begin(), identity.fileId.end());
  }

  [[nodiscard]] static bool readIdentity(
    const std::span<const std::byte> payload,
    std::size_t& offset,
    NativeDirectoryIdentity& identity)
  {
    if (
      !readLittleEndian(payload, offset, identity.volumeSerial) || offset > payload.size()
      || identity.fileId.size() > payload.size() - offset)
    {
      return false;
    }
    std::copy_n(
      payload.begin() + static_cast<std::ptrdiff_t>(offset),
      identity.fileId.size(),
      identity.fileId.begin());
    offset += identity.fileId.size();
    identity.available = true;
    return true;
  }

  [[nodiscard]] bool ensureColdFile(std::error_code& error)
  {
    if (m_file.valid())
    {
      error.clear();
      return true;
    }

    std::vector<wchar_t> tempPath(32'768U, L'\0');
    const DWORD pathLength = GetTempPathW(static_cast<DWORD>(tempPath.size()), tempPath.data());
    if (pathLength == 0U || pathLength >= tempPath.size())
    {
      error = pathLength == 0U ? win32Error(GetLastError()) : win32Error(ERROR_BUFFER_OVERFLOW);
      return false;
    }
    std::wstring directory(tempPath.data(), pathLength);
    if (!directory.empty() && directory.back() != L'\\' && directory.back() != L'/')
    {
      directory.push_back(L'\\');
    }

    static std::atomic_uint64_t nonce{0U};
    for (std::uint32_t attempt = 0U; attempt < 128U; ++attempt)
    {
      LARGE_INTEGER counter{};
      static_cast<void>(QueryPerformanceCounter(&counter));
      const std::uint64_t unique = nonce.fetch_add(1U, std::memory_order_relaxed);
      const std::wstring path = directory + L"fsdc-walker-frontier-p"
                                + std::to_wstring(GetCurrentProcessId()) + L"-t"
                                + std::to_wstring(GetCurrentThreadId()) + L"-"
                                + std::to_wstring(static_cast<std::uint64_t>(counter.QuadPart))
                                + L"-" + std::to_wstring(unique) + L".tmp";
      const HANDLE handle = CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE | DELETE,
        0U,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_FLAG_DELETE_ON_CLOSE
          | FILE_FLAG_RANDOM_ACCESS,
        nullptr);
      if (handle != INVALID_HANDLE_VALUE)
      {
        m_file = OwnedDirectoryHandle(handle);
        error.clear();
        return true;
      }
      const DWORD nativeError = GetLastError();
      if (nativeError != ERROR_FILE_EXISTS && nativeError != ERROR_ALREADY_EXISTS)
      {
        error = win32Error(nativeError);
        return false;
      }
    }
    error = win32Error(ERROR_FILE_EXISTS);
    return false;
  }

  [[nodiscard]] bool writeExact(
    const std::uint64_t offset,
    const std::span<const std::byte> bytes,
    std::error_code& error) const
  {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(m_file.get(), position, nullptr, FILE_BEGIN))
    {
      error = win32Error(GetLastError());
      return false;
    }
    std::size_t writtenTotal = 0U;
    while (writtenTotal < bytes.size())
    {
      const DWORD request = static_cast<DWORD>(
        std::min<std::size_t>(bytes.size() - writtenTotal, std::numeric_limits<DWORD>::max()));
      DWORD written = 0U;
      if (!WriteFile(m_file.get(), bytes.data() + writtenTotal, request, &written, nullptr))
      {
        error = win32Error(GetLastError());
        return false;
      }
      if (written == 0U)
      {
        error = win32Error(ERROR_WRITE_FAULT);
        return false;
      }
      writtenTotal += written;
    }
    return true;
  }

  [[nodiscard]] bool readExact(
    const std::uint64_t offset, const std::span<std::byte> bytes, std::error_code& error) const
  {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(m_file.get(), position, nullptr, FILE_BEGIN))
    {
      error = win32Error(GetLastError());
      return false;
    }
    std::size_t readTotal = 0U;
    while (readTotal < bytes.size())
    {
      const DWORD request = static_cast<DWORD>(
        std::min<std::size_t>(bytes.size() - readTotal, std::numeric_limits<DWORD>::max()));
      DWORD read = 0U;
      if (!ReadFile(m_file.get(), bytes.data() + readTotal, request, &read, nullptr))
      {
        error = win32Error(GetLastError());
        return false;
      }
      if (read == 0U)
      {
        error = win32Error(ERROR_HANDLE_EOF);
        return false;
      }
      readTotal += read;
    }
    return true;
  }

  [[nodiscard]] bool truncate(const std::uint64_t bytes, std::error_code& error) const
  {
    if (!m_file.valid())
    {
      if (bytes == 0U)
      {
        error.clear();
        return true;
      }
      error = win32Error(ERROR_INVALID_HANDLE);
      return false;
    }
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(bytes);
    if (
      !SetFilePointerEx(m_file.get(), position, nullptr, FILE_BEGIN) || !SetEndOfFile(m_file.get()))
    {
      error = win32Error(GetLastError());
      return false;
    }
    error.clear();
    return true;
  }

  [[nodiscard]] bool popCold(
    DeferredAuthorizedDirectoryWork& work, std::uint16_t& frameFlags, std::error_code& error)
  {
    constexpr std::size_t kHeaderBytes = 16U;
    constexpr std::size_t kFooterBytes = 8U;
    constexpr std::size_t kMinimumFrameBytes = kHeaderBytes + kFooterBytes;
    if (m_coldBytes < kMinimumFrameBytes || !m_file.valid())
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }

    std::array<std::byte, kFooterBytes> footer{};
    if (!readExact(m_coldBytes - footer.size(), footer, error))
    {
      return false;
    }
    std::size_t footerOffset = 0U;
    std::uint32_t payloadBytes = 0U;
    std::uint32_t footerMagic = 0U;
    if (
      !readLittleEndian(std::span<const std::byte>(footer), footerOffset, payloadBytes)
      || !readLittleEndian(std::span<const std::byte>(footer), footerOffset, footerMagic)
      || footerMagic != kFrameMagic || payloadBytes > kMaximumPayloadBytes)
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }
    const std::uint64_t frameBytes =
      kHeaderBytes + static_cast<std::uint64_t>(payloadBytes) + kFooterBytes;
    if (frameBytes > m_coldBytes)
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }
    const std::uint64_t frameOffset = m_coldBytes - frameBytes;
    std::vector<std::byte> frame(static_cast<std::size_t>(frameBytes));
    if (!readExact(frameOffset, frame, error))
    {
      return false;
    }

    std::size_t offset = 0U;
    std::uint32_t headerMagic = 0U;
    std::uint16_t version = 0U;
    frameFlags = 0U;
    std::uint32_t headerPayloadBytes = 0U;
    std::uint32_t expectedChecksum = 0U;
    if (
      !readLittleEndian(std::span<const std::byte>(frame), offset, headerMagic)
      || !readLittleEndian(std::span<const std::byte>(frame), offset, version)
      || !readLittleEndian(std::span<const std::byte>(frame), offset, frameFlags)
      || !readLittleEndian(std::span<const std::byte>(frame), offset, headerPayloadBytes)
      || !readLittleEndian(std::span<const std::byte>(frame), offset, expectedChecksum)
      || headerMagic != kFrameMagic || version != kFrameVersion
      || (frameFlags & ~kFrameAllowedFlags) != 0U || headerPayloadBytes != payloadBytes
      || offset != kHeaderBytes)
    {
      error = win32Error(ERROR_INVALID_DATA);
      return false;
    }
    const std::span<const std::byte> payload(frame.data() + offset, payloadBytes);
    if (fnv1a32(payload) != expectedChecksum)
    {
      error = win32Error(ERROR_CRC);
      return false;
    }
    if (!deserialize(payload, work, error))
    {
      return false;
    }
    if (!truncate(frameOffset, error))
    {
      return false;
    }
    m_coldBytes = frameOffset;
    --m_coldSize;
    error.clear();
    return true;
  }

  const std::size_t m_hotCapacity;
  const std::size_t m_hotByteCapacity;
  std::filesystem::path m_lexicalRoot;
  const NativeDirectoryWalkOptions& m_options;
  std::deque<HotRecord> m_hot;
  OwnedDirectoryHandle m_file;
  std::size_t m_hotBytes = 0U;
  std::size_t m_coldSize = 0U;
  std::uint64_t m_coldBytes = 0U;
  std::size_t m_peakHotSize = 0U;
  std::uint64_t m_peakHotBytes = 0U;
  std::uint64_t m_totalSpilled = 0U;
  std::size_t m_peakColdSize = 0U;
  std::uint64_t m_peakColdBytes = 0U;
  std::size_t m_checkpointOriginalHotRemaining = 0U;
  std::uint64_t m_checkpointToken = 0U;
  bool m_checkpointActive = false;
};

[[nodiscard]] bool sameNativeDirectoryIdentity(
  const NativeDirectoryIdentity& left, const NativeDirectoryIdentity& right) noexcept
{
  return left.available && right.available && left.volumeSerial == right.volumeSerial
         && left.fileId == right.fileId;
}

[[nodiscard]] AuthorizedChildOpenResult reopenDeferredAuthorizedDirectory(
  const HANDLE retainedRoot,
  const std::filesystem::path& lexicalRoot,
  const DeferredAuthorizedDirectoryWork& work,
  const NativeDirectoryWalkOptions& options,
  const NativeDirectoryWalker::CancellationCallback& isCancelled)
{
  if (cancellationRequested(isCancelled))
  {
    return AuthorizedChildOpenResult{
      AuthorizedChildOpenStatus::Failed, {}, win32Error(ERROR_OPERATION_ABORTED)};
  }
  std::error_code duplicateError;
  auto current =
    duplicateDirectoryHandle(reinterpret_cast<std::uintptr_t>(retainedRoot), duplicateError);
  if (!current)
  {
    return AuthorizedChildOpenResult{AuthorizedChildOpenStatus::Failed, {}, duplicateError};
  }

  std::filesystem::path currentLexical = lexicalRoot;
  for (const std::filesystem::path& componentPath : work.entry.relativePath)
  {
    if (cancellationRequested(isCancelled))
    {
      return AuthorizedChildOpenResult{
        AuthorizedChildOpenStatus::Failed, {}, win32Error(ERROR_OPERATION_ABORTED)};
    }
    const std::wstring component = componentPath.native();
    if (!acceptedRelativeComponent(component, options))
    {
      return AuthorizedChildOpenResult{
        AuthorizedChildOpenStatus::Failed, {}, win32Error(ERROR_INVALID_NAME)};
    }
    currentLexical = appendComponent(currentLexical, component);
    AuthorizedChildOpenResult child =
      openAuthorizedChildDirectory(current->get(), component, currentLexical, options);
    if (child.status != AuthorizedChildOpenStatus::Opened)
    {
      return child;
    }
    current = std::move(child.handle);
  }

  if (cancellationRequested(isCancelled))
  {
    return AuthorizedChildOpenResult{
      AuthorizedChildOpenStatus::Failed, {}, win32Error(ERROR_OPERATION_ABORTED)};
  }
  NativeDirectoryIdentity reopenedIdentity;
  std::error_code identityError;
  if (!querySafeIdentity(current->get(), options, reopenedIdentity, identityError))
  {
    const AuthorizedChildOpenStatus status = childOpenStatusForError(identityError.value());
    return AuthorizedChildOpenResult{status, {}, identityError};
  }
  if (!sameNativeDirectoryIdentity(reopenedIdentity, work.entry.identity))
  {
    return AuthorizedChildOpenResult{
      AuthorizedChildOpenStatus::IdentityChanged, {}, win32Error(ERROR_INVALID_DATA)};
  }
  return AuthorizedChildOpenResult{AuthorizedChildOpenStatus::Opened, std::move(*current), {}};
}

class ResumableAuthorizedWalk final
{
  struct ActiveDirectory final
  {
    ActiveDirectory(
      const AuthorizedDirectoryFrontier::Checkpoint checkpointValue,
      AuthorizedDirectoryWork work,
      const NativeDirectoryWalkOptions& options)
      : checkpoint(checkpointValue)
      , lexicalPath(std::move(work.lexicalPath))
      , relativePath(std::move(work.relativePath))
      , cursor(std::move(work.handle), lexicalPath, relativePath, options)
    {}

    AuthorizedDirectoryFrontier::Checkpoint checkpoint;
    std::filesystem::path lexicalPath;
    std::filesystem::path relativePath;
    AuthorizedDirectoryCursor cursor;
    bool caseSensitive = false;
    NativeDirectoryIdentity pinnedParentIdentity;
  };

public:
  ResumableAuthorizedWalk(
    const std::uintptr_t authorizedRootHandle,
    std::filesystem::path lexicalRoot,
    NativeDirectoryWalkOptions options,
    NativeDirectoryWalker::AuthorizedHandleLease handleLease)
    : m_lexicalRoot(std::move(lexicalRoot))
    , m_options(std::move(options))
    , m_handleLease(std::move(handleLease))
  {
    initialize(authorizedRootHandle);
  }

  [[nodiscard]] const std::optional<NativeDirectoryWalkError>& initializationError() const noexcept
  {
    return m_initializationError;
  }

  [[nodiscard]] NativeDirectoryWalker::AuthorizedAdvanceResult advance(
    const NativeDirectoryWalker::EntryCallback& onEntry,
    const NativeDirectoryWalker::CancellationCallback& isCancelled,
    const NativeDirectoryWalker::AuthorizedWalkQuantum& quantum,
    const NativeDirectoryWalker::DescendCallback& shouldDescend,
    const NativeDirectoryWalker::YieldCallback& shouldYield)
  {
    using AdvanceStatus = NativeDirectoryWalker::AuthorizedAdvanceStatus;
    if (m_terminalStatus.has_value())
    {
      return result(*m_terminalStatus, 0U, 0U);
    }
    if (quantum.maxEntries == 0U || quantum.maxDirectories == 0U)
    {
      fail(
        NativeDirectoryWalkOperation::ReadDirectory,
        m_lexicalRoot,
        std::make_error_code(std::errc::invalid_argument));
      return result(AdvanceStatus::Failed, 0U, 0U);
    }
    if (cancellationRequested(isCancelled))
    {
      m_terminalStatus = AdvanceStatus::Cancelled;
      return result(*m_terminalStatus, 0U, 0U);
    }
    if (yieldRequested(shouldYield))
    {
      return result(AdvanceStatus::Yielded, 0U, 0U);
    }
    if (m_initializationError.has_value())
    {
      m_error = m_initializationError;
      m_terminalStatus = AdvanceStatus::Failed;
      return result(*m_terminalStatus, 0U, 0U);
    }

    std::size_t quantumEntries = 0U;
    std::size_t quantumDirectories = 0U;
    if (!m_rootStarted)
    {
      m_rootStarted = true;
      if (!startDirectory(
            AuthorizedDirectoryWork{
              std::move(m_initialRoot), m_lexicalRoot, std::filesystem::path()},
            isCancelled,
            quantumDirectories))
      {
        return result(*m_terminalStatus, quantumEntries, quantumDirectories);
      }
    }

    while (true)
    {
      if (cancellationRequested(isCancelled))
      {
        m_terminalStatus = AdvanceStatus::Cancelled;
        return result(*m_terminalStatus, quantumEntries, quantumDirectories);
      }
      // Check only at a cursor boundary.  Calling a pause callback from the
      // entry callback would block this synchronous advance and prevent the
      // producer future from becoming ready, which in turn prevents the
      // coordinator from acknowledging the pause.  A resumable Yielded
      // result keeps the current cursor and avoids both the deadlock and any
      // skipped entry.
      if (yieldRequested(shouldYield))
      {
        return result(AdvanceStatus::Yielded, quantumEntries, quantumDirectories);
      }
      if (!m_active.has_value())
      {
        if (m_frontier->empty())
        {
          synchronizeFrontierStatistics();
          m_terminalStatus = AdvanceStatus::Completed;
          return result(*m_terminalStatus, quantumEntries, quantumDirectories);
        }
        if (quantumDirectories >= quantum.maxDirectories)
        {
          return result(AdvanceStatus::Yielded, quantumEntries, quantumDirectories);
        }
        if (!openNextDeferred(onEntry, isCancelled, quantumDirectories))
        {
          if (m_terminalStatus.has_value())
          {
            return result(*m_terminalStatus, quantumEntries, quantumDirectories);
          }
          continue;
        }
      }

      if (yieldRequested(shouldYield))
      {
        return result(AdvanceStatus::Yielded, quantumEntries, quantumDirectories);
      }

      NativeDirectoryEntry entry;
      std::error_code readError;
      const AuthorizedCursorAdvance cursorAdvance = m_active->cursor.next(entry, readError);
      if (cursorAdvance == AuthorizedCursorAdvance::End)
      {
        if (!finishActiveDirectory(quantumDirectories))
        {
          return result(*m_terminalStatus, quantumEntries, quantumDirectories);
        }
        continue;
      }
      if (cursorAdvance == AuthorizedCursorAdvance::SkippedInvalidName)
      {
        ++m_statistics.invalidNameEntriesSkipped;
        ++quantumEntries;
        if (quantumEntries >= quantum.maxEntries)
        {
          return result(AdvanceStatus::Yielded, quantumEntries, quantumDirectories);
        }
        continue;
      }
      if (cursorAdvance == AuthorizedCursorAdvance::Error)
      {
        if (!skipOrFailActive(
              readError, NativeDirectoryWalkOperation::ReadDirectory, quantumDirectories))
        {
          return result(*m_terminalStatus, quantumEntries, quantumDirectories);
        }
        continue;
      }

      entry.parentIdentity = m_active->pinnedParentIdentity;
      if (entry.identity.available)
      {
        entry.identity.volumeSerial = m_active->pinnedParentIdentity.volumeSerial;
      }
      ++m_statistics.entriesVisited;
      ++quantumEntries;
      if (entry.isDirectory() && !directoryAdmission(entry, m_options, m_statistics))
      {
        continue;
      }
      std::optional<AuthorizedDirectoryWork> openedChild;
      if (entry.isDirectory() && !m_options.metadataOnlyChildren)
      {
        inspectChildDirectory(entry, openedChild);
      }

      if (!openedChild.has_value())
      {
        if (onEntry)
        {
          onEntry(entry);
        }
      }
      else if (shouldDescend && !shouldDescend(entry))
      {
        if (onEntry)
        {
          onEntry(entry);
        }
      }
      else
      {
        std::error_code frontierError;
        if (!m_frontier->push(DeferredAuthorizedDirectoryWork{entry}, frontierError))
        {
          fail(NativeDirectoryWalkOperation::SpoolDirectory, entry.path, frontierError);
          synchronizeFrontierStatistics();
          return result(*m_terminalStatus, quantumEntries, quantumDirectories);
        }
        synchronizeFrontierStatistics();
      }

      if (cancellationRequested(isCancelled))
      {
        m_terminalStatus = AdvanceStatus::Cancelled;
        return result(*m_terminalStatus, quantumEntries, quantumDirectories);
      }
      if (yieldRequested(shouldYield))
      {
        return result(AdvanceStatus::Yielded, quantumEntries, quantumDirectories);
      }
      if (quantumEntries >= quantum.maxEntries)
      {
        return result(AdvanceStatus::Yielded, quantumEntries, quantumDirectories);
      }
    }
  }

private:
  using AdvanceStatus = NativeDirectoryWalker::AuthorizedAdvanceStatus;

  void initialize(const std::uintptr_t authorizedRootHandle)
  {
    if (m_lexicalRoot.empty())
    {
      m_initializationError = NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::NormalizeRoot,
        m_lexicalRoot,
        std::make_error_code(std::errc::invalid_argument)};
      return;
    }
    if (protectedRootPath(m_lexicalRoot))
    {
      m_initializationError = NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::InspectRoot,
        m_lexicalRoot,
        std::make_error_code(std::errc::permission_denied)};
      return;
    }
    std::error_code duplicateError;
    auto duplicatedRoot = duplicateDirectoryHandle(authorizedRootHandle, duplicateError);
    if (!duplicatedRoot)
    {
      m_initializationError = NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::InspectRoot, m_lexicalRoot, duplicateError};
      return;
    }
    auto retainedRoot = duplicateDirectoryHandle(authorizedRootHandle, duplicateError);
    if (!retainedRoot)
    {
      m_initializationError = NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::InspectRoot, m_lexicalRoot, duplicateError};
      return;
    }
    SafeAttributeInfo rootTag{};
    std::error_code rootAttributeError;
    if (!querySafeAttributes(duplicatedRoot->get(), m_options, rootTag, rootAttributeError))
    {
      m_initializationError = NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::InspectRoot, m_lexicalRoot, rootAttributeError};
      return;
    }
    if (
      rejectedReparsePoint(rootTag.attributes, rootTag.reparseTag, m_options.reparseAccess)
      || (rootTag.attributes & FILE_ATTRIBUTE_DIRECTORY) == 0U)
    {
      m_initializationError = NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::InspectRoot,
        m_lexicalRoot,
        std::make_error_code(
          (rootTag.attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U
            ? std::errc::too_many_symbolic_link_levels
            : std::errc::not_a_directory)};
      return;
    }
    constexpr std::size_t kMaxQueuedAuthorizedDirectories = 4096U;
    const std::size_t pendingCapacity =
      std::min(m_options.maxPendingDirectories, kMaxQueuedAuthorizedDirectories);
    m_initialRoot = std::move(*duplicatedRoot);
    m_retainedRoot = std::move(*retainedRoot);
    m_frontier =
      std::make_unique<AuthorizedDirectoryFrontier>(pendingCapacity, m_lexicalRoot, m_options);
  }

  [[nodiscard]] bool startDirectory(
    AuthorizedDirectoryWork work,
    const NativeDirectoryWalker::CancellationCallback& isCancelled,
    std::size_t& quantumDirectories)
  {
    if (cancellationRequested(isCancelled))
    {
      m_terminalStatus = AdvanceStatus::Cancelled;
      return false;
    }
    const AuthorizedDirectoryFrontier::Checkpoint checkpoint = m_frontier->checkpoint();
    ++m_statistics.directoriesOpened;
    m_active.emplace(checkpoint, std::move(work), m_options);
    std::error_code metadataError;
    if (!queryCaseSensitiveDirectory(
          m_active->cursor.handle(), m_options, m_active->caseSensitive, metadataError))
    {
      return skipOrFailActive(
        metadataError, NativeDirectoryWalkOperation::ReadMetadata, quantumDirectories);
    }
    if (m_active->caseSensitive)
    {
      ++m_statistics.caseSensitiveDirectoriesObserved;
      if (m_options.rejectCaseSensitiveDirectories)
      {
        if (m_active->relativePath.empty())
        {
          fail(
            NativeDirectoryWalkOperation::ReadMetadata,
            m_active->lexicalPath,
            win32Error(ERROR_NOT_SUPPORTED));
          return false;
        }
        ++m_statistics.caseSensitiveDirectoriesSkipped;
        return commitAndCloseActive(quantumDirectories);
      }
    }
    if (!m_active->cursor.queryIdentity(m_active->pinnedParentIdentity, metadataError))
    {
      return skipOrFailActive(
        metadataError, NativeDirectoryWalkOperation::ReadMetadata, quantumDirectories);
    }
    return true;
  }

  [[nodiscard]] bool openNextDeferred(
    const NativeDirectoryWalker::EntryCallback& onEntry,
    const NativeDirectoryWalker::CancellationCallback& isCancelled,
    std::size_t& quantumDirectories)
  {
    DeferredAuthorizedDirectoryWork deferred;
    std::error_code frontierError;
    if (!m_frontier->pop(deferred, frontierError))
    {
      fail(NativeDirectoryWalkOperation::SpoolDirectory, m_lexicalRoot, frontierError);
      synchronizeFrontierStatistics();
      return false;
    }
    if (protectedRootPath(deferred.entry.path))
    {
      ++m_statistics.intrinsicDirectoriesSkipped;
      return false;
    }
    AuthorizedChildOpenResult reopened = reopenDeferredAuthorizedDirectory(
      m_retainedRoot.get(), m_lexicalRoot, deferred, m_options, isCancelled);
    if (
      reopened.status == AuthorizedChildOpenStatus::Failed
      && reopened.error.value() == ERROR_OPERATION_ABORTED && cancellationRequested(isCancelled))
    {
      m_terminalStatus = AdvanceStatus::Cancelled;
      return false;
    }
    switch (reopened.status)
    {
      case AuthorizedChildOpenStatus::Opened:
        break;
      case AuthorizedChildOpenStatus::Missing:
        ++m_statistics.vanishedDirectoriesSkipped;
        ++quantumDirectories;
        return false;
      case AuthorizedChildOpenStatus::Inaccessible:
        ++m_statistics.inaccessibleDirectoriesSkipped;
        ++quantumDirectories;
        return false;
      case AuthorizedChildOpenStatus::ReparsePoint:
        ++m_statistics.reparseDirectoriesSkipped;
        ++quantumDirectories;
        return false;
      case AuthorizedChildOpenStatus::IdentityChanged:
      case AuthorizedChildOpenStatus::Failed:
        ++m_statistics.identityChangedDirectoriesSkipped;
        ++quantumDirectories;
        return false;
    }
    if (onEntry)
    {
      onEntry(deferred.entry);
    }
    if (cancellationRequested(isCancelled))
    {
      m_terminalStatus = AdvanceStatus::Cancelled;
      return false;
    }
    const bool started = startDirectory(
      AuthorizedDirectoryWork{
        std::move(reopened.handle), deferred.entry.path, deferred.entry.relativePath},
      isCancelled,
      quantumDirectories);
    return started && m_active.has_value();
  }

  void inspectChildDirectory(
    NativeDirectoryEntry& entry, std::optional<AuthorizedDirectoryWork>& openedChild)
  {
    if (rejectedReparsePoint(entry.attributes, entry.reparseTag, m_options.reparseAccess))
    {
      ++m_statistics.reparseDirectoriesSkipped;
      return;
    }
    AuthorizedChildOpenResult child = openAuthorizedChildDirectory(
      m_active->cursor.handle(), entry.name.native(), entry.path, m_options);
    switch (child.status)
    {
      case AuthorizedChildOpenStatus::Opened: {
        NativeDirectoryIdentity openedIdentity;
        std::error_code openedIdentityError;
        if (!querySafeIdentity(child.handle.get(), m_options, openedIdentity, openedIdentityError))
        {
          const AuthorizedChildOpenStatus identityStatus =
            childOpenStatusForError(openedIdentityError.value());
          if (identityStatus == AuthorizedChildOpenStatus::Missing)
          {
            ++m_statistics.vanishedDirectoriesSkipped;
          }
          else if (identityStatus == AuthorizedChildOpenStatus::Inaccessible)
          {
            ++m_statistics.inaccessibleDirectoriesSkipped;
          }
          else
          {
            ++m_statistics.identityChangedDirectoriesSkipped;
          }
          return;
        }
        if (!sameNativeDirectoryIdentity(openedIdentity, entry.identity))
        {
          ++m_statistics.identityChangedDirectoriesSkipped;
          return;
        }
        openedChild.emplace(
          AuthorizedDirectoryWork{std::move(child.handle), entry.path, entry.relativePath});
        return;
      }
      case AuthorizedChildOpenStatus::Missing:
        ++m_statistics.vanishedDirectoriesSkipped;
        return;
      case AuthorizedChildOpenStatus::Inaccessible:
        ++m_statistics.inaccessibleDirectoriesSkipped;
        return;
      case AuthorizedChildOpenStatus::ReparsePoint:
        entry.attributes |= kNativeFileAttributeReparsePoint;
        ++m_statistics.reparseDirectoriesSkipped;
        return;
      case AuthorizedChildOpenStatus::IdentityChanged:
      case AuthorizedChildOpenStatus::Failed:
        ++m_statistics.identityChangedDirectoriesSkipped;
        return;
    }
  }

  [[nodiscard]] bool finishActiveDirectory(std::size_t& quantumDirectories)
  {
    bool finalCaseSensitive = false;
    std::error_code finalCaseSensitivityError;
    if (!queryCaseSensitiveDirectory(
          m_active->cursor.handle(), m_options, finalCaseSensitive, finalCaseSensitivityError))
    {
      return skipOrFailActive(
        finalCaseSensitivityError, NativeDirectoryWalkOperation::ReadMetadata, quantumDirectories);
    }
    if (finalCaseSensitive != m_active->caseSensitive)
    {
      return skipOrFailActive(
        win32Error(ERROR_NOT_SUPPORTED),
        NativeDirectoryWalkOperation::ReadMetadata,
        quantumDirectories);
    }
    return commitAndCloseActive(quantumDirectories);
  }

  [[nodiscard]] bool commitAndCloseActive(std::size_t& quantumDirectories)
  {
    std::error_code commitError;
    const auto checkpoint = m_active->checkpoint;
    const std::filesystem::path lexicalPath = m_active->lexicalPath;
    m_active.reset();
    if (!m_frontier->commit(checkpoint, commitError))
    {
      fail(NativeDirectoryWalkOperation::SpoolDirectory, lexicalPath, commitError);
      synchronizeFrontierStatistics();
      return false;
    }
    ++quantumDirectories;
    synchronizeFrontierStatistics();
    return true;
  }

  [[nodiscard]] bool skipOrFailActive(
    const std::error_code& error,
    const NativeDirectoryWalkOperation operation,
    std::size_t& quantumDirectories)
  {
    const auto checkpoint = m_active->checkpoint;
    const std::filesystem::path lexicalPath = m_active->lexicalPath;
    const bool isRoot = m_active->relativePath.empty();
    m_active.reset();
    if (isRoot)
    {
      fail(operation, lexicalPath, error);
      return false;
    }
    std::error_code rollbackError;
    if (!m_frontier->rollback(checkpoint, rollbackError))
    {
      fail(NativeDirectoryWalkOperation::SpoolDirectory, lexicalPath, rollbackError);
      synchronizeFrontierStatistics();
      return false;
    }
    const AuthorizedChildOpenStatus status = childOpenStatusForError(error.value());
    if (status == AuthorizedChildOpenStatus::Missing)
    {
      ++m_statistics.vanishedDirectoriesSkipped;
    }
    else if (status == AuthorizedChildOpenStatus::Inaccessible)
    {
      ++m_statistics.inaccessibleDirectoriesSkipped;
    }
    else
    {
      ++m_statistics.identityChangedDirectoriesSkipped;
    }
    ++quantumDirectories;
    synchronizeFrontierStatistics();
    return true;
  }

  void fail(
    const NativeDirectoryWalkOperation operation,
    const std::filesystem::path& path,
    const std::error_code& error)
  {
    m_error = NativeDirectoryWalkError{operation, path, error};
    m_terminalStatus = AdvanceStatus::Failed;
  }

  void synchronizeFrontierStatistics()
  {
    if (!m_frontier)
    {
      return;
    }
    m_statistics.peakPendingDirectories = m_frontier->peakHotSize();
    m_statistics.spilledDirectories = m_frontier->totalSpilled();
    m_statistics.peakSpilledDirectories = m_frontier->peakColdSize();
    m_statistics.frontierSpoolPeakBytes = m_frontier->peakColdBytes();
    m_statistics.peakPendingDirectoryBytes = m_frontier->peakHotBytes();
  }

  [[nodiscard]] NativeDirectoryWalker::AuthorizedAdvanceResult result(
    const AdvanceStatus status,
    const std::size_t quantumEntries,
    const std::size_t quantumDirectories) const
  {
    return NativeDirectoryWalker::AuthorizedAdvanceResult{
      status, m_statistics, m_error, quantumEntries, quantumDirectories};
  }

  std::filesystem::path m_lexicalRoot;
  NativeDirectoryWalkOptions m_options;
  NativeDirectoryWalker::AuthorizedHandleLease m_handleLease;
  OwnedDirectoryHandle m_initialRoot;
  OwnedDirectoryHandle m_retainedRoot;
  std::unique_ptr<AuthorizedDirectoryFrontier> m_frontier;
  std::optional<ActiveDirectory> m_active;
  NativeDirectoryWalkStatistics m_statistics;
  std::optional<NativeDirectoryWalkError> m_initializationError;
  std::optional<NativeDirectoryWalkError> m_error;
  std::optional<AdvanceStatus> m_terminalStatus;
  bool m_rootStarted = false;
};

[[nodiscard]] NativeDirectoryWalkResult walkAuthorizedWindows(
  const std::uintptr_t authorizedRootHandle,
  const std::filesystem::path& lexicalRoot,
  const NativeDirectoryWalker::EntryCallback& onEntry,
  const NativeDirectoryWalker::CancellationCallback& isCancelled,
  const NativeDirectoryWalkOptions& options,
  const NativeDirectoryWalker::DescendCallback& shouldDescend)
{
  NativeDirectoryWalkStatistics statistics;
  if (cancellationRequested(isCancelled))
  {
    return cancelledResult(std::move(statistics));
  }
  if (lexicalRoot.empty())
  {
    return failedResult(
      std::move(statistics),
      NativeDirectoryWalkOperation::NormalizeRoot,
      lexicalRoot,
      std::make_error_code(std::errc::invalid_argument));
  }
  if (protectedRootPath(lexicalRoot))
  {
    return failedResult(
      std::move(statistics),
      NativeDirectoryWalkOperation::InspectRoot,
      lexicalRoot,
      win32Error(ERROR_ACCESS_DENIED));
  }

  std::error_code duplicateError;
  auto duplicatedRoot = duplicateDirectoryHandle(authorizedRootHandle, duplicateError);
  if (!duplicatedRoot)
  {
    return failedResult(
      std::move(statistics),
      NativeDirectoryWalkOperation::InspectRoot,
      lexicalRoot,
      duplicateError);
  }
  auto retainedRoot = duplicateDirectoryHandle(authorizedRootHandle, duplicateError);
  if (!retainedRoot)
  {
    return failedResult(
      std::move(statistics),
      NativeDirectoryWalkOperation::InspectRoot,
      lexicalRoot,
      duplicateError);
  }
  SafeAttributeInfo rootTag{};
  std::error_code rootAttributeError;
  if (!querySafeAttributes(duplicatedRoot->get(), options, rootTag, rootAttributeError))
  {
    return failedResult(
      std::move(statistics),
      NativeDirectoryWalkOperation::InspectRoot,
      lexicalRoot,
      rootAttributeError);
  }
  if (
    rejectedReparsePoint(rootTag.attributes, rootTag.reparseTag, options.reparseAccess)
    || (rootTag.attributes & FILE_ATTRIBUTE_DIRECTORY) == 0U)
  {
    return failedResult(
      std::move(statistics),
      NativeDirectoryWalkOperation::InspectRoot,
      lexicalRoot,
      std::make_error_code(
        (rootTag.attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U
          ? std::errc::too_many_symbolic_link_levels
          : std::errc::not_a_directory));
  }

  // Deferred directory work stores a locator plus the identity observed by
  // the pinned parent cursor, not an open HANDLE. Reopening later walks from a
  // retained root handle no-follow and requires that exact identity. This
  // keeps wide trees bounded without consuming the operation handle budget.
  constexpr std::size_t kMaxQueuedAuthorizedDirectories = 4096U;
  const std::size_t pendingCapacity =
    std::min(options.maxPendingDirectories, kMaxQueuedAuthorizedDirectories);
  AuthorizedDirectoryFrontier frontier(pendingCapacity, lexicalRoot, options);
  std::optional<NativeDirectoryWalkError> walkError;
  bool cancelled = false;
  const auto synchronizeFrontierStatistics = [&]() {
    statistics.peakPendingDirectories = frontier.peakHotSize();
    statistics.spilledDirectories = frontier.totalSpilled();
    statistics.peakSpilledDirectories = frontier.peakColdSize();
    statistics.frontierSpoolPeakBytes = frontier.peakColdBytes();
    statistics.peakPendingDirectoryBytes = frontier.peakHotBytes();
  };

  std::function<bool(AuthorizedDirectoryWork)> processDirectory;
  processDirectory = [&](AuthorizedDirectoryWork work) -> bool {
    const AuthorizedDirectoryFrontier::Checkpoint frontierCheckpoint = frontier.checkpoint();
    const auto skipCurrentDirectory = [&](const std::error_code& error) {
      if (work.relativePath.empty())
      {
        return false;
      }
      std::error_code rollbackError;
      if (!frontier.rollback(frontierCheckpoint, rollbackError))
      {
        walkError = NativeDirectoryWalkError{
          NativeDirectoryWalkOperation::SpoolDirectory, work.lexicalPath, rollbackError};
        synchronizeFrontierStatistics();
        return false;
      }
      const AuthorizedChildOpenStatus status = childOpenStatusForError(error.value());
      if (status == AuthorizedChildOpenStatus::Missing)
      {
        ++statistics.vanishedDirectoriesSkipped;
      }
      else if (status == AuthorizedChildOpenStatus::Inaccessible)
      {
        ++statistics.inaccessibleDirectoriesSkipped;
      }
      else
      {
        ++statistics.identityChangedDirectoriesSkipped;
      }
      return true;
    };
    const auto commitCurrentDirectory = [&]() {
      std::error_code commitError;
      if (!frontier.commit(frontierCheckpoint, commitError))
      {
        walkError = NativeDirectoryWalkError{
          NativeDirectoryWalkOperation::SpoolDirectory, work.lexicalPath, commitError};
        synchronizeFrontierStatistics();
        return false;
      }
      synchronizeFrontierStatistics();
      return true;
    };
    ++statistics.directoriesOpened;
    AuthorizedDirectoryCursor cursor(
      std::move(work.handle), work.lexicalPath, work.relativePath, options);
    bool caseSensitive = false;
    std::error_code caseSensitivityError;
    if (!queryCaseSensitiveDirectory(cursor.handle(), options, caseSensitive, caseSensitivityError))
    {
      if (skipCurrentDirectory(caseSensitivityError))
      {
        return true;
      }
      if (walkError.has_value())
      {
        return false;
      }
      walkError = NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::ReadMetadata, work.lexicalPath, caseSensitivityError};
      return false;
    }
    if (caseSensitive)
    {
      ++statistics.caseSensitiveDirectoriesObserved;
      if (options.rejectCaseSensitiveDirectories)
      {
        if (!work.relativePath.empty())
        {
          ++statistics.caseSensitiveDirectoriesSkipped;
          return commitCurrentDirectory();
        }
        walkError = NativeDirectoryWalkError{
          NativeDirectoryWalkOperation::ReadMetadata,
          work.lexicalPath,
          win32Error(ERROR_NOT_SUPPORTED)};
        return false;
      }
    }
    NativeDirectoryIdentity pinnedParentIdentity;
    std::error_code parentIdentityError;
    if (!cursor.queryIdentity(pinnedParentIdentity, parentIdentityError))
    {
      if (skipCurrentDirectory(parentIdentityError))
      {
        return true;
      }
      if (walkError.has_value())
      {
        return false;
      }
      walkError = NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::ReadMetadata, work.lexicalPath, parentIdentityError};
      return false;
    }
    while (true)
    {
      if (cancellationRequested(isCancelled))
      {
        cancelled = true;
        return false;
      }

      NativeDirectoryEntry entry;
      std::error_code readError;
      const AuthorizedCursorAdvance advance = cursor.next(entry, readError);
      if (advance == AuthorizedCursorAdvance::End)
      {
        bool finalCaseSensitive = false;
        std::error_code finalCaseSensitivityError;
        if (!queryCaseSensitiveDirectory(
              cursor.handle(), options, finalCaseSensitive, finalCaseSensitivityError))
        {
          if (skipCurrentDirectory(finalCaseSensitivityError))
          {
            return true;
          }
          if (walkError.has_value())
          {
            return false;
          }
          walkError = NativeDirectoryWalkError{
            NativeDirectoryWalkOperation::ReadMetadata,
            work.lexicalPath,
            finalCaseSensitivityError};
          return false;
        }
        if (finalCaseSensitive != caseSensitive)
        {
          if (skipCurrentDirectory(win32Error(ERROR_NOT_SUPPORTED)))
          {
            return true;
          }
          if (walkError.has_value())
          {
            return false;
          }
          walkError = NativeDirectoryWalkError{
            NativeDirectoryWalkOperation::ReadMetadata,
            work.lexicalPath,
            win32Error(ERROR_NOT_SUPPORTED)};
          return false;
        }
        return commitCurrentDirectory();
      }
      if (advance == AuthorizedCursorAdvance::SkippedInvalidName)
      {
        ++statistics.invalidNameEntriesSkipped;
        continue;
      }
      if (advance == AuthorizedCursorAdvance::Error)
      {
        if (skipCurrentDirectory(readError))
        {
          return true;
        }
        if (walkError.has_value())
        {
          return false;
        }
        walkError = NativeDirectoryWalkError{
          NativeDirectoryWalkOperation::ReadDirectory, work.lexicalPath, readError};
        return false;
      }

      entry.parentIdentity = pinnedParentIdentity;
      if (entry.identity.available)
      {
        entry.identity.volumeSerial = pinnedParentIdentity.volumeSerial;
      }
      ++statistics.entriesVisited;
      if (entry.isDirectory() && !directoryAdmission(entry, options, statistics))
      {
        continue;
      }
      std::optional<AuthorizedDirectoryWork> openedChild;
      if (entry.isDirectory() && !options.metadataOnlyChildren)
      {
        if (rejectedReparsePoint(entry.attributes, entry.reparseTag, options.reparseAccess))
        {
          ++statistics.reparseDirectoriesSkipped;
        }
        else
        {
          AuthorizedChildOpenResult child =
            openAuthorizedChildDirectory(cursor.handle(), entry.name.native(), entry.path, options);
          switch (child.status)
          {
            case AuthorizedChildOpenStatus::Opened: {
              NativeDirectoryIdentity openedIdentity;
              std::error_code openedIdentityError;
              if (!querySafeIdentity(
                    child.handle.get(), options, openedIdentity, openedIdentityError))
              {
                const AuthorizedChildOpenStatus identityStatus =
                  childOpenStatusForError(openedIdentityError.value());
                if (identityStatus == AuthorizedChildOpenStatus::Missing)
                {
                  ++statistics.vanishedDirectoriesSkipped;
                  break;
                }
                if (identityStatus == AuthorizedChildOpenStatus::Inaccessible)
                {
                  ++statistics.inaccessibleDirectoriesSkipped;
                  break;
                }
                ++statistics.identityChangedDirectoriesSkipped;
                break;
              }
              if (!sameNativeDirectoryIdentity(openedIdentity, entry.identity))
              {
                ++statistics.identityChangedDirectoriesSkipped;
                break;
              }
              openedChild.emplace(
                AuthorizedDirectoryWork{std::move(child.handle), entry.path, entry.relativePath});
              break;
            }
            case AuthorizedChildOpenStatus::Missing:
              ++statistics.vanishedDirectoriesSkipped;
              break;
            case AuthorizedChildOpenStatus::Inaccessible:
              ++statistics.inaccessibleDirectoriesSkipped;
              break;
            case AuthorizedChildOpenStatus::ReparsePoint:
              entry.attributes |= kNativeFileAttributeReparsePoint;
              ++statistics.reparseDirectoriesSkipped;
              break;
            case AuthorizedChildOpenStatus::IdentityChanged:
              ++statistics.identityChangedDirectoriesSkipped;
              break;
            case AuthorizedChildOpenStatus::Failed:
              ++statistics.identityChangedDirectoriesSkipped;
              break;
          }
        }
      }

      if (!openedChild.has_value())
      {
        if (onEntry)
        {
          onEntry(entry);
        }
        if (cancellationRequested(isCancelled))
        {
          cancelled = true;
          return false;
        }
        continue;
      }
      if (shouldDescend && !shouldDescend(entry))
      {
        if (onEntry)
        {
          onEntry(entry);
        }
        if (cancellationRequested(isCancelled))
        {
          cancelled = true;
          return false;
        }
        continue;
      }

      std::error_code frontierError;
      if (!frontier.push(DeferredAuthorizedDirectoryWork{entry}, frontierError))
      {
        walkError = NativeDirectoryWalkError{
          NativeDirectoryWalkOperation::SpoolDirectory, entry.path, frontierError};
        synchronizeFrontierStatistics();
        return false;
      }
      synchronizeFrontierStatistics();
    }
  };

  if (!processDirectory(
        AuthorizedDirectoryWork{std::move(*duplicatedRoot), lexicalRoot, std::filesystem::path()}))
  {
    if (walkError.has_value())
    {
      return NativeDirectoryWalkResult{
        NativeDirectoryWalkStatus::Failed, std::move(statistics), std::move(walkError)};
    }
    return cancelledResult(std::move(statistics));
  }
  while (!frontier.empty())
  {
    if (cancellationRequested(isCancelled))
    {
      return cancelledResult(std::move(statistics));
    }
    DeferredAuthorizedDirectoryWork deferred;
    std::error_code frontierError;
    if (!frontier.pop(deferred, frontierError))
    {
      synchronizeFrontierStatistics();
      return failedResult(
        std::move(statistics),
        NativeDirectoryWalkOperation::SpoolDirectory,
        lexicalRoot,
        frontierError);
    }
    AuthorizedChildOpenResult reopened = reopenDeferredAuthorizedDirectory(
      retainedRoot->get(), lexicalRoot, deferred, options, isCancelled);
    if (
      reopened.status == AuthorizedChildOpenStatus::Failed
      && reopened.error.value() == ERROR_OPERATION_ABORTED && cancellationRequested(isCancelled))
    {
      return cancelledResult(std::move(statistics));
    }
    switch (reopened.status)
    {
      case AuthorizedChildOpenStatus::Opened:
        break;
      case AuthorizedChildOpenStatus::Missing:
        ++statistics.vanishedDirectoriesSkipped;
        continue;
      case AuthorizedChildOpenStatus::Inaccessible:
        ++statistics.inaccessibleDirectoriesSkipped;
        continue;
      case AuthorizedChildOpenStatus::ReparsePoint:
        ++statistics.reparseDirectoriesSkipped;
        continue;
      case AuthorizedChildOpenStatus::IdentityChanged:
        ++statistics.identityChangedDirectoriesSkipped;
        continue;
      case AuthorizedChildOpenStatus::Failed:
        // The root is still pinned and every component was reopened no-follow.
        // An unclassified metadata/open failure therefore rejects only this
        // identity-bound subtree; it must not discard other included scopes.
        ++statistics.identityChangedDirectoriesSkipped;
        continue;
    }
    if (onEntry)
    {
      onEntry(deferred.entry);
    }
    if (cancellationRequested(isCancelled))
    {
      return cancelledResult(std::move(statistics));
    }
    AuthorizedDirectoryWork work{
      std::move(reopened.handle), deferred.entry.path, deferred.entry.relativePath};
    if (!processDirectory(std::move(work)))
    {
      if (walkError.has_value())
      {
        return NativeDirectoryWalkResult{
          NativeDirectoryWalkStatus::Failed, std::move(statistics), std::move(walkError)};
      }
      return cancelledResult(std::move(statistics));
    }
  }
  synchronizeFrontierStatistics();
  static_cast<void>(cancelled);
  return NativeDirectoryWalkResult{
    NativeDirectoryWalkStatus::Completed, std::move(statistics), std::nullopt};
}

#else

enum class CursorAdvance
{
  Entry,
  End,
  Error,
};

[[nodiscard]] NativeDirectoryTimestamp
  timestampFromSystemTime(const std::chrono::system_clock::time_point time) noexcept
{
  const auto seconds = std::chrono::floor<std::chrono::seconds>(time.time_since_epoch());
  const auto nanoseconds =
    std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch() - seconds);
  return NativeDirectoryTimestamp{seconds.count(), static_cast<std::uint32_t>(nanoseconds.count())};
}

[[nodiscard]] NativeDirectoryTimestamp
  timestampFromFileTime(const std::filesystem::file_time_type time) noexcept
{
  const auto fileNow = std::filesystem::file_time_type::clock::now();
  const auto systemNow = std::chrono::system_clock::now();
  return timestampFromSystemTime(
    systemNow + std::chrono::duration_cast<std::chrono::system_clock::duration>(time - fileNow));
}

class PortableDirectoryCursor final
{
public:
  PortableDirectoryCursor(
    std::filesystem::path directory, std::filesystem::directory_iterator iterator)
    : m_directory(std::move(directory)), m_iterator(std::move(iterator))
  {}

  [[nodiscard]] const std::filesystem::path& directory() const noexcept
  {
    return m_directory;
  }

  [[nodiscard]] CursorAdvance next(std::filesystem::directory_entry& entry, std::error_code& error)
  {
    if (m_pendingError)
    {
      error = std::exchange(m_pendingError, {});
      return CursorAdvance::Error;
    }
    if (m_iterator == std::filesystem::directory_iterator())
    {
      return CursorAdvance::End;
    }

    entry = *m_iterator;
    m_iterator.increment(m_pendingError);
    return CursorAdvance::Entry;
  }

private:
  std::filesystem::path m_directory;
  std::filesystem::directory_iterator m_iterator;
  std::error_code m_pendingError;
};

enum class OpenDirectoryStatus
{
  Opened,
  Skipped,
  Failed,
};

struct OpenPortableDirectoryResult final
{
  OpenDirectoryStatus status = OpenDirectoryStatus::Failed;
  std::optional<PortableDirectoryCursor> cursor;
  std::optional<NativeDirectoryWalkError> error;
};

[[nodiscard]] OpenPortableDirectoryResult openPortableDirectory(
  const std::filesystem::path& directory,
  const bool isRoot,
  NativeDirectoryWalkStatistics& statistics)
{
  std::error_code error;
  const std::filesystem::file_status status = std::filesystem::symlink_status(directory, error);
  if (error)
  {
    if (!isRoot && error == std::errc::no_such_file_or_directory)
    {
      return OpenPortableDirectoryResult{OpenDirectoryStatus::Skipped, std::nullopt, std::nullopt};
    }
    return OpenPortableDirectoryResult{
      OpenDirectoryStatus::Failed,
      std::nullopt,
      NativeDirectoryWalkError{
        isRoot ? NativeDirectoryWalkOperation::InspectRoot
               : NativeDirectoryWalkOperation::OpenDirectory,
        directory,
        error}};
  }
  if (std::filesystem::is_symlink(status))
  {
    if (!isRoot)
    {
      ++statistics.reparseDirectoriesSkipped;
      return OpenPortableDirectoryResult{OpenDirectoryStatus::Skipped, std::nullopt, std::nullopt};
    }
    return OpenPortableDirectoryResult{
      OpenDirectoryStatus::Failed,
      std::nullopt,
      NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::InspectRoot,
        directory,
        std::make_error_code(std::errc::too_many_symbolic_link_levels)}};
  }
  if (!std::filesystem::is_directory(status))
  {
    if (!isRoot)
    {
      return OpenPortableDirectoryResult{OpenDirectoryStatus::Skipped, std::nullopt, std::nullopt};
    }
    return OpenPortableDirectoryResult{
      OpenDirectoryStatus::Failed,
      std::nullopt,
      NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::InspectRoot,
        directory,
        std::make_error_code(std::errc::not_a_directory)}};
  }

  std::filesystem::directory_iterator iterator(directory, error);
  if (error)
  {
    return OpenPortableDirectoryResult{
      OpenDirectoryStatus::Failed,
      std::nullopt,
      NativeDirectoryWalkError{NativeDirectoryWalkOperation::OpenDirectory, directory, error}};
  }
  ++statistics.directoriesOpened;
  return OpenPortableDirectoryResult{
    OpenDirectoryStatus::Opened,
    PortableDirectoryCursor(directory, std::move(iterator)),
    std::nullopt};
}

[[nodiscard]] std::optional<NativeDirectoryEntry>
  portableEntry(const std::filesystem::directory_entry& source, std::error_code& error)
{
  const std::filesystem::file_status linkStatus = source.symlink_status(error);
  if (error)
  {
    return std::nullopt;
  }

  const bool isReparsePoint = std::filesystem::is_symlink(linkStatus);
  bool isDirectory = std::filesystem::is_directory(linkStatus);
  if (isReparsePoint)
  {
    std::error_code targetError;
    isDirectory = std::filesystem::is_directory(source.status(targetError));
  }

  std::uint64_t size = 0;
  if (!isReparsePoint && std::filesystem::is_regular_file(linkStatus))
  {
    size = source.file_size(error);
    if (error)
    {
      return std::nullopt;
    }
  }

  NativeDirectoryTimestamp lastWriteTime;
  if (!isReparsePoint)
  {
    const auto fileTime = source.last_write_time(error);
    if (error)
    {
      return std::nullopt;
    }
    lastWriteTime = timestampFromFileTime(fileTime);
  }

  std::uint32_t attributes = 0U;
  if (isDirectory)
  {
    attributes |= kNativeFileAttributeDirectory;
  }
  if (isReparsePoint)
  {
    attributes |= kNativeFileAttributeReparsePoint;
  }

  return NativeDirectoryEntry{
    source.path(), source.path().filename(), {}, attributes, size, {}, {}, lastWriteTime};
}

[[nodiscard]] NativeDirectoryWalkResult walkPortable(
  const std::filesystem::path& root,
  const NativeDirectoryWalker::EntryCallback& onEntry,
  const NativeDirectoryWalker::CancellationCallback& isCancelled,
  const NativeDirectoryWalkOptions& options,
  const NativeDirectoryWalker::DescendCallback& shouldDescend)
{
  NativeDirectoryWalkStatistics statistics;
  if (cancellationRequested(isCancelled))
  {
    return cancelledResult(std::move(statistics));
  }

  std::error_code error;
  std::filesystem::path normalizedRoot = std::filesystem::absolute(root, error);
  if (error)
  {
    return failedResult(
      std::move(statistics), NativeDirectoryWalkOperation::NormalizeRoot, root, error);
  }
  normalizedRoot = normalizedRoot.lexically_normal();

  if (protectedRootPath(normalizedRoot))
  {
    return failedResult(
      std::move(statistics),
      NativeDirectoryWalkOperation::InspectRoot,
      normalizedRoot,
      std::make_error_code(std::errc::permission_denied));
  }

  auto rootOpen = openPortableDirectory(normalizedRoot, true, statistics);
  if (rootOpen.status == OpenDirectoryStatus::Failed)
  {
    return NativeDirectoryWalkResult{
      NativeDirectoryWalkStatus::Failed, std::move(statistics), std::move(rootOpen.error)};
  }

  NativeDirectoryWorkDeque pending(options.maxPendingDirectories);
  std::optional<PortableDirectoryCursor> current(std::move(*rootOpen.cursor));
  std::vector<PortableDirectoryCursor> suspendedCursors;

  while (true)
  {
    if (cancellationRequested(isCancelled))
    {
      return cancelledResult(std::move(statistics));
    }
    if (!current)
    {
      if (!suspendedCursors.empty())
      {
        current.emplace(std::move(suspendedCursors.back()));
        suspendedCursors.pop_back();
        continue;
      }
      auto nextDirectory = pending.popLocal();
      if (!nextDirectory)
      {
        break;
      }
      if (protectedRootPath(*nextDirectory))
      {
        ++statistics.intrinsicDirectoriesSkipped;
        continue;
      }
      auto opened = openPortableDirectory(*nextDirectory, false, statistics);
      if (opened.status == OpenDirectoryStatus::Failed)
      {
        return NativeDirectoryWalkResult{
          NativeDirectoryWalkStatus::Failed, std::move(statistics), std::move(opened.error)};
      }
      if (opened.status == OpenDirectoryStatus::Opened)
      {
        current.emplace(std::move(*opened.cursor));
      }
      continue;
    }

    std::filesystem::directory_entry source;
    std::error_code readError;
    const CursorAdvance advance = current->next(source, readError);
    if (advance == CursorAdvance::End)
    {
      current.reset();
      continue;
    }
    if (advance == CursorAdvance::Error)
    {
      return failedResult(
        std::move(statistics),
        NativeDirectoryWalkOperation::ReadDirectory,
        current->directory(),
        readError);
    }
    if (cancellationRequested(isCancelled))
    {
      return cancelledResult(std::move(statistics));
    }

    std::error_code metadataError;
    auto entry = portableEntry(source, metadataError);
    if (!entry)
    {
      return failedResult(
        std::move(statistics),
        NativeDirectoryWalkOperation::ReadMetadata,
        source.path(),
        metadataError);
    }

    ++statistics.entriesVisited;
    if (entry->isDirectory() && !directoryAdmission(*entry, options, statistics))
    {
      continue;
    }
    if (onEntry)
    {
      onEntry(*entry);
    }
    if (cancellationRequested(isCancelled))
    {
      return cancelledResult(std::move(statistics));
    }

    if (!entry->isDirectory())
    {
      continue;
    }
    if (entry->isReparsePoint())
    {
      ++statistics.reparseDirectoriesSkipped;
      continue;
    }
    if (shouldDescend && !shouldDescend(*entry))
    {
      continue;
    }
    if (pending.tryPushLocal(entry->path))
    {
      statistics.peakPendingDirectories =
        std::max(statistics.peakPendingDirectories, pending.size());
      continue;
    }

    ++statistics.inlineDirectoryFallbacks;
    auto opened = openPortableDirectory(entry->path, false, statistics);
    if (opened.status == OpenDirectoryStatus::Failed)
    {
      return NativeDirectoryWalkResult{
        NativeDirectoryWalkStatus::Failed, std::move(statistics), std::move(opened.error)};
    }
    if (opened.status == OpenDirectoryStatus::Opened)
    {
      suspendedCursors.push_back(std::move(*current));
      current.emplace(std::move(*opened.cursor));
    }
  }

  return NativeDirectoryWalkResult{
    NativeDirectoryWalkStatus::Completed, std::move(statistics), std::nullopt};
}

#endif

}  // namespace

struct NativeDirectoryWalker::AuthorizedSession::Impl final
{
#ifdef _WIN32
  Impl(
    const std::uintptr_t authorizedRootHandle,
    const std::filesystem::path& lexicalRoot,
    AuthorizedHandleLease handleLease,
    const NativeDirectoryWalkOptions& options)
    : walk(authorizedRootHandle, lexicalRoot, options, std::move(handleLease))
  {}

  ResumableAuthorizedWalk walk;
#else
  Impl(
    const std::uintptr_t,
    const std::filesystem::path& lexicalRoot,
    AuthorizedHandleLease handleLease,
    const NativeDirectoryWalkOptions& options)
    : root(lexicalRoot), options(options), handleLease(std::move(handleLease))
  {}

  std::filesystem::path root;
  NativeDirectoryWalkOptions options;
  AuthorizedHandleLease handleLease;
  bool completed = false;
#endif
};

NativeDirectoryWalker::AuthorizedSession::AuthorizedSession(std::unique_ptr<Impl> impl) noexcept
  : m_impl(std::move(impl))
{}

NativeDirectoryWalker::AuthorizedSession::~AuthorizedSession() = default;
NativeDirectoryWalker::AuthorizedSession::AuthorizedSession(AuthorizedSession&&) noexcept = default;
NativeDirectoryWalker::AuthorizedSession&
  NativeDirectoryWalker::AuthorizedSession::operator=(AuthorizedSession&&) noexcept = default;

NativeDirectoryWalker::AuthorizedAdvanceResult NativeDirectoryWalker::AuthorizedSession::advance(
  const EntryCallback& onEntry, const CancellationCallback& isCancelled)
{
  return advance(onEntry, isCancelled, AuthorizedWalkQuantum{}, {}, {});
}

NativeDirectoryWalker::AuthorizedAdvanceResult NativeDirectoryWalker::AuthorizedSession::advance(
  const EntryCallback& onEntry,
  const CancellationCallback& isCancelled,
  const AuthorizedWalkQuantum& quantum,
  const DescendCallback& shouldDescend,
  const YieldCallback& shouldYield)
{
  if (!m_impl)
  {
    return AuthorizedAdvanceResult{
      AuthorizedAdvanceStatus::Failed,
      {},
      NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::OpenDirectory,
        {},
        std::make_error_code(std::errc::invalid_argument)}};
  }
#ifdef _WIN32
  return m_impl->walk.advance(onEntry, isCancelled, quantum, shouldDescend, shouldYield);
#else
  if (m_impl->completed)
  {
    return AuthorizedAdvanceResult{AuthorizedAdvanceStatus::Completed};
  }
  m_impl->completed = true;
  const NativeDirectoryWalkResult walked =
    walkPortable(m_impl->root, onEntry, isCancelled, m_impl->options, shouldDescend);
  AuthorizedAdvanceStatus status = AuthorizedAdvanceStatus::Failed;
  if (walked.status == NativeDirectoryWalkStatus::Completed)
  {
    status = AuthorizedAdvanceStatus::Completed;
  }
  else if (walked.status == NativeDirectoryWalkStatus::Cancelled)
  {
    status = AuthorizedAdvanceStatus::Cancelled;
  }
  return AuthorizedAdvanceResult{status, walked.statistics, walked.error};
#endif
}

NativeDirectoryWalker::AuthorizedSessionResult NativeDirectoryWalker::beginAuthorizedRoot(
  const std::uintptr_t authorizedRootHandle,
  const std::filesystem::path& lexicalRoot,
  AuthorizedHandleLease handleLease,
  const NativeDirectoryWalkOptions& options)
{
  if (
    !handleLease.valid() || handleLease.count() != AuthorizedTraversalHandleLeaseCount
    || lexicalRoot.empty())
  {
    return std::unexpected(
      NativeDirectoryWalkError{
        NativeDirectoryWalkOperation::NormalizeRoot,
        lexicalRoot,
        std::make_error_code(std::errc::invalid_argument)});
  }
  auto impl = std::make_unique<AuthorizedSession::Impl>(
    authorizedRootHandle, lexicalRoot, std::move(handleLease), options);
#ifdef _WIN32
  if (impl->walk.initializationError().has_value())
  {
    return std::unexpected(*impl->walk.initializationError());
  }
#endif
  return AuthorizedSession(std::move(impl));
}

NativeDirectoryWalkResult NativeDirectoryWalker::walk(
  const std::filesystem::path& root,
  const EntryCallback& onEntry,
  const CancellationCallback& isCancelled,
  const NativeDirectoryWalkOptions& options,
  const DescendCallback& shouldDescend)
{
#ifdef _WIN32
  return walkWindows(root, onEntry, isCancelled, options, shouldDescend);
#else
  return walkPortable(root, onEntry, isCancelled, options, shouldDescend);
#endif
}

NativeDirectoryWalkResult NativeDirectoryWalker::walkAuthorizedRoot(
  const std::uintptr_t authorizedRootHandle,
  const std::filesystem::path& lexicalRoot,
  const EntryCallback& onEntry,
  const CancellationCallback& isCancelled,
  const NativeDirectoryWalkOptions& options,
  const DescendCallback& shouldDescend)
{
#ifdef _WIN32
  auto impl = std::make_unique<AuthorizedSession::Impl>(
    authorizedRootHandle, lexicalRoot, AuthorizedHandleLease{}, options);
  if (impl->walk.initializationError().has_value())
  {
    return NativeDirectoryWalkResult{
      NativeDirectoryWalkStatus::Failed, {}, *impl->walk.initializationError()};
  }
  AuthorizedSession session(std::move(impl));
  AuthorizedAdvanceResult advanced;
  do
  {
    advanced = session.advance(onEntry, isCancelled, AuthorizedWalkQuantum{}, shouldDescend);
  } while (advanced.status == AuthorizedAdvanceStatus::Yielded);

  NativeDirectoryWalkStatus status = NativeDirectoryWalkStatus::Failed;
  if (advanced.status == AuthorizedAdvanceStatus::Completed)
  {
    status = NativeDirectoryWalkStatus::Completed;
  }
  else if (advanced.status == AuthorizedAdvanceStatus::Cancelled)
  {
    status = NativeDirectoryWalkStatus::Cancelled;
  }
  return NativeDirectoryWalkResult{status, advanced.statistics, advanced.error};
#else
  static_cast<void>(authorizedRootHandle);
  return walkPortable(lexicalRoot, onEntry, isCancelled, options, shouldDescend);
#endif
}

}  // namespace dedup
