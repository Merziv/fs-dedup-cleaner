#include "NativeDirectoryWalker.h"

#include "IntrinsicPathPolicy.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QFileInfo>
#include <QtCore/QDir>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#endif

namespace {

class TestFailure final : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

class TestSkipped final : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

void require(const bool condition, const char* expression, const char* file, const int line)
{
  if (!condition)
  {
    throw TestFailure(
      std::string(file) + ':' + std::to_string(line) + ": requirement failed: " + expression);
  }
}

#define REQUIRE(expression) require((expression), #expression, __FILE__, __LINE__)

[[nodiscard]] std::uint64_t uniqueValue() noexcept
{
  return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
}

#ifdef _WIN32

[[nodiscard]] bool
  startsWith(const std::wstring_view value, const std::wstring_view prefix) noexcept
{
  return value.size() >= prefix.size() && value.substr(0U, prefix.size()) == prefix;
}

[[nodiscard]] std::filesystem::path extendedPath(const std::filesystem::path& input)
{
  std::wstring native = std::filesystem::absolute(input).native();
  std::ranges::replace(native, L'/', L'\\');
  if (startsWith(native, L"\\\\?\\"))
  {
    return std::filesystem::path(std::move(native));
  }
  if (startsWith(native, L"\\\\"))
  {
    return std::filesystem::path(L"\\\\?\\UNC\\" + native.substr(2U));
  }
  return std::filesystem::path(L"\\\\?\\" + native);
}

class ScopedHandle final
{
public:
  ScopedHandle() = default;
  explicit ScopedHandle(const HANDLE handle) noexcept : m_handle(handle)
  {}
  ~ScopedHandle()
  {
    reset();
  }

  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;
  ScopedHandle(ScopedHandle&& other) noexcept
    : m_handle(std::exchange(other.m_handle, INVALID_HANDLE_VALUE))
  {}
  ScopedHandle& operator=(ScopedHandle&& other) noexcept
  {
    if (this != &other)
    {
      reset();
      m_handle = std::exchange(other.m_handle, INVALID_HANDLE_VALUE);
    }
    return *this;
  }

  [[nodiscard]] HANDLE get() const noexcept
  {
    return m_handle;
  }

  [[nodiscard]] bool valid() const noexcept
  {
    return m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE;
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

[[nodiscard]] ScopedHandle openDirectoryHandle(const std::filesystem::path& directory)
{
  const std::filesystem::path native = extendedPath(directory);
  return ScopedHandle(CreateFileW(
    native.c_str(),
    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | FILE_TRAVERSE
      | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
    nullptr));
}

[[nodiscard]] dedup::NativeDirectoryIdentity
  legacyIdentityForPath(const std::filesystem::path& path)
{
  ScopedHandle handle(CreateFileW(
    extendedPath(path).c_str(),
    FILE_READ_ATTRIBUTES | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
    nullptr));
  REQUIRE(handle.valid());
  BY_HANDLE_FILE_INFORMATION information{};
  REQUIRE(GetFileInformationByHandle(handle.get(), &information) != FALSE);
  const std::uint64_t fileId = (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32U)
                               | static_cast<std::uint64_t>(information.nFileIndexLow);
  dedup::NativeDirectoryIdentity identity;
  identity.volumeSerial = information.dwVolumeSerialNumber;
  std::memcpy(identity.fileId.data(), &fileId, sizeof(fileId));
  identity.available = true;
  return identity;
}

[[nodiscard]] bool
  renamePath(const std::filesystem::path& source, const std::filesystem::path& destination)
{
  return MoveFileExW(
           extendedPath(source).c_str(), extendedPath(destination).c_str(), MOVEFILE_WRITE_THROUGH)
         != FALSE;
}

[[nodiscard]] bool enableCaseSensitiveNames(const std::filesystem::path& directory)
{
  ScopedHandle handle = openDirectoryHandle(directory);
  if (!handle.valid())
  {
    return false;
  }
  struct CaseSensitiveDirectoryInfo
  {
    ULONG flags;
  };
  constexpr FILE_INFO_BY_HANDLE_CLASS kCaseSensitiveInformation =
    static_cast<FILE_INFO_BY_HANDLE_CLASS>(23);
  constexpr ULONG kCaseSensitiveDirectoryFlag = 0x00000001U;
  CaseSensitiveDirectoryInfo info{kCaseSensitiveDirectoryFlag};
  return SetFileInformationByHandle(
           handle.get(), kCaseSensitiveInformation, &info, static_cast<DWORD>(sizeof(info)))
         != FALSE;
}

#endif

class TemporaryDirectory final
{
public:
  TemporaryDirectory()
  {
    std::error_code error;
    const std::filesystem::path base = std::filesystem::temp_directory_path(error);
    if (error)
    {
      throw TestFailure("temp_directory_path failed: " + error.message());
    }

    for (std::uint32_t attempt = 0; attempt < 100U; ++attempt)
    {
      m_path =
        base
        / ("NativeDirectoryWalkerTests-" + std::to_string(uniqueValue()) + '-' + std::to_string(attempt));
      if (std::filesystem::create_directory(m_path, error))
      {
        return;
      }
      if (error && error != std::errc::file_exists)
      {
        throw TestFailure("create temp directory failed: " + error.message());
      }
      error.clear();
    }
    throw TestFailure("could not create a unique temporary directory");
  }

  ~TemporaryDirectory()
  {
    if (!m_autoRemove)
    {
      return;
    }
    std::error_code ignored;
#ifdef _WIN32
    std::filesystem::remove_all(extendedPath(m_path), ignored);
#else
    std::filesystem::remove_all(m_path, ignored);
#endif
  }

  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const noexcept
  {
    return m_path;
  }

  void disarmCleanup() noexcept
  {
    m_autoRemove = false;
  }

private:
  std::filesystem::path m_path;
  bool m_autoRemove{true};
};

void createDirectory(const std::filesystem::path& path)
{
#ifdef _WIN32
  const std::filesystem::path native = extendedPath(path);
  if (CreateDirectoryW(native.c_str(), nullptr) == FALSE && GetLastError() != ERROR_ALREADY_EXISTS)
  {
    throw TestFailure("CreateDirectoryW failed: " + std::to_string(GetLastError()));
  }
#else
  std::error_code error;
  if (!std::filesystem::create_directory(path, error) && error)
  {
    throw TestFailure("create_directory failed: " + error.message());
  }
#endif
}

void writeFile(const std::filesystem::path& path, const std::string_view contents)
{
#ifdef _WIN32
  const std::filesystem::path native = extendedPath(path);
  const HANDLE handle = CreateFileW(
    native.c_str(),
    GENERIC_WRITE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    CREATE_ALWAYS,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  if (handle == INVALID_HANDLE_VALUE)
  {
    throw TestFailure("CreateFileW failed: " + std::to_string(GetLastError()));
  }
  DWORD written = 0U;
  const bool succeeded =
    WriteFile(handle, contents.data(), static_cast<DWORD>(contents.size()), &written, nullptr)
    != FALSE;
  const DWORD writeError = succeeded ? ERROR_SUCCESS : GetLastError();
  static_cast<void>(CloseHandle(handle));
  if (!succeeded || written != contents.size())
  {
    throw TestFailure("WriteFile failed: " + std::to_string(writeError));
  }
#else
  std::ofstream output(path, std::ios::binary);
  output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  if (!output)
  {
    throw TestFailure("ofstream write failed");
  }
#endif
}

[[nodiscard]] bool createDirectorySymlink(
  const std::filesystem::path& target, const std::filesystem::path& link, std::string& failure)
{
#ifdef _WIN32
  constexpr DWORD kAllowUnprivilegedCreate = 0x2U;
  const std::filesystem::path nativeTarget = extendedPath(target);
  const std::filesystem::path nativeLink = extendedPath(link);
  if (
    CreateSymbolicLinkW(
      nativeLink.c_str(),
      nativeTarget.c_str(),
      SYMBOLIC_LINK_FLAG_DIRECTORY | kAllowUnprivilegedCreate)
    != FALSE)
  {
    return true;
  }

  DWORD error = GetLastError();
  if (
    error == ERROR_INVALID_PARAMETER
    && CreateSymbolicLinkW(nativeLink.c_str(), nativeTarget.c_str(), SYMBOLIC_LINK_FLAG_DIRECTORY)
         != FALSE)
  {
    return true;
  }
  error = GetLastError();
  failure = "CreateSymbolicLinkW unavailable: " + std::to_string(error);
  return false;
#else
  std::error_code error;
  std::filesystem::create_directory_symlink(target, link, error);
  if (!error)
  {
    return true;
  }
  failure = "create_directory_symlink unavailable: " + error.message();
  return false;
#endif
}

enum class JunctionCreationStatus
{
  Created,
  UnsupportedFilesystem,
  Failed,
};

#ifdef _WIN32
class ScopedDirectoryJunction final
{
public:
  ScopedDirectoryJunction(std::filesystem::path path, TemporaryDirectory* owner)
    : m_path(std::move(path)), m_owner(owner)
  {
  }

  ~ScopedDirectoryJunction()
  {
    if (m_path.empty())
    {
      return;
    }
    if (RemoveDirectoryW(extendedPath(m_path).c_str()) == FALSE && m_owner != nullptr)
    {
      // Never let recursive temporary-directory cleanup traverse a junction
      // whose removal failed. Retaining one small test directory is safer than
      // risking deletion of the shared build directory it targets.
      m_owner->disarmCleanup();
    }
  }

  ScopedDirectoryJunction(const ScopedDirectoryJunction&) = delete;
  ScopedDirectoryJunction& operator=(const ScopedDirectoryJunction&) = delete;

private:
  std::filesystem::path m_path;
  TemporaryDirectory* m_owner{nullptr};
};
#endif

[[nodiscard]] JunctionCreationStatus createDirectoryJunction(
  const std::filesystem::path& target, const std::filesystem::path& junction, std::string& failure)
{
#ifdef _WIN32
  createDirectory(junction);
  const std::filesystem::path nativeJunction = extendedPath(junction);
  ScopedHandle handle(CreateFileW(
    nativeJunction.c_str(),
    GENERIC_WRITE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
    nullptr));
  if (!handle.valid())
  {
    failure = "CreateFileW(junction) failed: " + std::to_string(GetLastError());
    return JunctionCreationStatus::Failed;
  }

  std::wstring printName = std::filesystem::absolute(target).native();
  std::ranges::replace(printName, L'/', L'\\');
  if (startsWith(printName, L"\\\\?\\"))
  {
    printName.erase(0U, 4U);
  }
  const std::wstring substituteName = L"\\??\\" + printName;
  struct MountPointReparseData
  {
    DWORD tag;
    WORD dataLength;
    WORD reserved;
    WORD substituteNameOffset;
    WORD substituteNameLength;
    WORD printNameOffset;
    WORD printNameLength;
    WCHAR pathBuffer[1];
  };
  const std::size_t substituteBytes = substituteName.size() * sizeof(wchar_t);
  const std::size_t printBytes = printName.size() * sizeof(wchar_t);
  const std::size_t pathBytes = substituteBytes + sizeof(wchar_t) + printBytes + sizeof(wchar_t);
  const std::size_t totalBytes = offsetof(MountPointReparseData, pathBuffer) + pathBytes;
  std::vector<std::byte> storage(totalBytes);
  auto* data = reinterpret_cast<MountPointReparseData*>(storage.data());
  data->tag = IO_REPARSE_TAG_MOUNT_POINT;
  data->dataLength = static_cast<WORD>(totalBytes - 8U);
  data->reserved = 0U;
  data->substituteNameOffset = 0U;
  data->substituteNameLength = static_cast<WORD>(substituteBytes);
  data->printNameOffset = static_cast<WORD>(substituteBytes + sizeof(wchar_t));
  data->printNameLength = static_cast<WORD>(printBytes);
  std::memcpy(data->pathBuffer, substituteName.data(), substituteBytes);
  std::memcpy(
    reinterpret_cast<std::byte*>(data->pathBuffer) + data->printNameOffset,
    printName.data(),
    printBytes);

  DWORD returned = 0U;
  if (
    DeviceIoControl(
      handle.get(),
      FSCTL_SET_REPARSE_POINT,
      data,
      static_cast<DWORD>(totalBytes),
      nullptr,
      0U,
      &returned,
      nullptr))
  {
    return JunctionCreationStatus::Created;
  }
  const DWORD error = GetLastError();
  failure = "FSCTL_SET_REPARSE_POINT failed: " + std::to_string(error);
  if (
    error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION
    || error == ERROR_REPARSE_TAG_INVALID)
  {
    return JunctionCreationStatus::UnsupportedFilesystem;
  }
  return JunctionCreationStatus::Failed;
#else
  static_cast<void>(target);
  static_cast<void>(junction);
  failure = "junctions are Windows-only";
  return JunctionCreationStatus::UnsupportedFilesystem;
#endif
}

void entryMetadataAndLargeFetch()
{
  TemporaryDirectory temporary;
  const std::filesystem::path child = temporary.path() / "child";
  const std::filesystem::path file = child / "sample.bin";
  createDirectory(child);
  constexpr std::string_view kPayload = "native walker payload";
  writeFile(file, kPayload);

  std::optional<dedup::NativeDirectoryEntry> fileEntry;
  std::optional<dedup::NativeDirectoryEntry> directoryEntry;
  const auto result = dedup::NativeDirectoryWalker::walk(
    temporary.path(), [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.name == std::filesystem::path("sample.bin"))
      {
        fileEntry = entry;
      }
      if (entry.name == std::filesystem::path("child"))
      {
        directoryEntry = entry;
      }
    });

  REQUIRE(result.completed());
  REQUIRE(!result.error.has_value());
  REQUIRE(fileEntry.has_value());
  REQUIRE(directoryEntry.has_value());
  REQUIRE(directoryEntry->isDirectory());
  REQUIRE(!directoryEntry->isReparsePoint());
  REQUIRE(!fileEntry->isDirectory());
  REQUIRE(fileEntry->size == kPayload.size());
  REQUIRE(fileEntry->lastWriteTimeUtc.available());
  REQUIRE(fileEntry->path.filename() == fileEntry->name);
  REQUIRE(result.statistics.directoriesOpened == 2U);
#ifdef _WIN32
  REQUIRE(startsWith(fileEntry->path.native(), L"\\\\?\\"));
  REQUIRE(result.statistics.largeFetchAttempted);
  REQUIRE(result.statistics.largeFetchUsed || result.statistics.largeFetchFallbackUsed);
#endif
}

void supportsLongPaths()
{
  TemporaryDirectory temporary;
  std::filesystem::path current = temporary.path();
  std::uint32_t index = 0U;
  while (current.native().size() <= 300U)
  {
    current /= "segment_" + std::to_string(index++) + "_abcdefghijklmnop";
    createDirectory(current);
  }
  const std::filesystem::path leaf = current / "long-path-leaf.bin";
  writeFile(leaf, "long path");

  std::optional<dedup::NativeDirectoryEntry> found;
  const auto result = dedup::NativeDirectoryWalker::walk(
    temporary.path(), [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.name == std::filesystem::path("long-path-leaf.bin"))
      {
        found = entry;
      }
    });

  REQUIRE(result.completed());
  REQUIRE(found.has_value());
  REQUIRE(found->path.native().size() > 260U);
  REQUIRE(found->size == std::string_view("long path").size());
}

void cancellationStopsBetweenEntries()
{
  TemporaryDirectory temporary;
  writeFile(temporary.path() / "one.bin", "one");
  writeFile(temporary.path() / "two.bin", "two");
  writeFile(temporary.path() / "three.bin", "three");

  bool cancel = false;
  std::uint64_t callbacks = 0U;
  const auto result = dedup::NativeDirectoryWalker::walk(
    temporary.path(),
    [&](const dedup::NativeDirectoryEntry&) {
      ++callbacks;
      cancel = true;
    },
    [&cancel] { return cancel; });

  REQUIRE(result.status == dedup::NativeDirectoryWalkStatus::Cancelled);
  REQUIRE(!result.error.has_value());
  REQUIRE(callbacks == 1U);
  REQUIRE(result.statistics.entriesVisited == 1U);
}

void intrinsicProtectedRootPolicyMatchesExactRootComponents()
{
  REQUIRE(dedup::kIntrinsicPathPolicyVersion == 1U);
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"C:\\Windows"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"c:/WINDOWS/System32"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"C:\\data\\..\\Windows\\System32"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"C:\\.\\ProgramData"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"C:\\\\Recovery\\Logs"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"C:/Program Files (x86)/App"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"C:/SYSTEM VOLUME INFORMATION"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"C:/$recycle.bin"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"\\\\server\\share\\Recovery\\Logs"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"\\\\server\\share\\folder\\..\\Recycler"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"\\\\?\\C:\\Config.Msi"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(L"\\\\?\\UNC\\server\\share\\Config.Msi"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(
    L"\\\\?\\Volume{01234567-89AB-CDEF-0123-456789ABCDEF}\\Windows\\System32"));
  REQUIRE(dedup::isIntrinsicProtectedRootPath(
    L"\\\\.\\Volume{01234567-89AB-CDEF-0123-456789ABCDEF}\\$Recycle.Bin"));
  REQUIRE(!dedup::isIntrinsicProtectedRootPath(L"C:/Users/Windows"));
  REQUIRE(!dedup::isIntrinsicProtectedRootPath(L"C:/Users/./Windows"));
  REQUIRE(!dedup::isIntrinsicProtectedRootPath(L"C:/Users/data/../Windows"));
  REQUIRE(!dedup::isIntrinsicProtectedRootPath(L"C:/data/$Recycle.Bin"));
  REQUIRE(!dedup::isIntrinsicProtectedRootPath(
    L"\\\\?\\Volume{01234567-89AB-CDEF-0123-456789ABCDEF}\\Users\\Windows"));
  REQUIRE(!dedup::isIntrinsicProtectedRootPath(L"C:/"));
  REQUIRE(!dedup::isIntrinsicProtectedRootPath(L"relative/Windows"));
  REQUIRE(!dedup::isIntrinsicProtectedRootPath(L"folder/../Windows"));
  REQUIRE(dedup::isIntrinsicProtectedRootDirectoryName(L"pRoGrAmDaTa"));
  REQUIRE(!dedup::isIntrinsicProtectedRootDirectoryName(L"ProgramData.old"));
}

void applicationDirectoryAliasesRemainProtectedAndJunctionsAreNotFollowed()
{
#ifdef _WIN32
  const QString logicalApplicationDirectory = QCoreApplication::applicationDirPath();
  REQUIRE(!logicalApplicationDirectory.isEmpty());
  const QFileInfo applicationDirectoryInfo(logicalApplicationDirectory);
  const QString canonicalApplicationDirectory = applicationDirectoryInfo.canonicalFilePath();
  REQUIRE(!canonicalApplicationDirectory.isEmpty());

  const QStringList& applicationPrefixes = dedup::intrinsicApplicationDirectoryPrefixes();
  REQUIRE(!applicationPrefixes.isEmpty());
  for (const QString& prefix : applicationPrefixes)
  {
    REQUIRE(!prefix.isEmpty());
    const QString descendant = QDir(prefix).filePath(QStringLiteral("policy-alias-sentinel"));
    REQUIRE(dedup::isIntrinsicProtectedRootPath(descendant.toStdWString()));
    REQUIRE(dedup::isIntrinsicProtectedRootFilesystemPath(
      std::filesystem::path(QDir::toNativeSeparators(descendant).toStdWString())));
  }
  REQUIRE(std::ranges::any_of(applicationPrefixes, [&](const QString& prefix) {
    return prefix.compare(
             QDir::cleanPath(QDir::fromNativeSeparators(canonicalApplicationDirectory)),
             Qt::CaseInsensitive)
           == 0;
  }));

  TemporaryDirectory temporary;
  const std::filesystem::path parent = temporary.path() / "junction-parent";
  const std::filesystem::path junction = parent / "application-directory-alias";
  createDirectory(parent);
  std::string failure;
  const JunctionCreationStatus junctionStatus = createDirectoryJunction(
    std::filesystem::path(QDir::toNativeSeparators(logicalApplicationDirectory).toStdWString()),
    junction,
    failure);
  if (junctionStatus == JunctionCreationStatus::UnsupportedFilesystem)
  {
    throw TestSkipped(failure);
  }
  if (junctionStatus != JunctionCreationStatus::Created)
  {
    throw TestFailure(failure);
  }
  // Remove the junction before TemporaryDirectory performs recursive cleanup;
  // the target is the shared build directory and must never be traversed.
  const ScopedDirectoryJunction junctionCleanup(junction, &temporary);
  REQUIRE(dedup::isIntrinsicProtectedRootFilesystemPath(junction));

  const std::filesystem::path executablePath = std::filesystem::path(
    QDir::toNativeSeparators(QCoreApplication::applicationFilePath()).toStdWString());
  const std::filesystem::path executableName = executablePath.filename();
  // A persisted exclusion can name a child through the junction rather than
  // the junction itself. Resolve aliases for this configuration-style check;
  // the ordinary traversal call remains cheap and no-follow.
  const QString aliasExecutable = QDir(QDir::fromNativeSeparators(
    QString::fromStdWString(junction.wstring()))).filePath(
      QString::fromStdWString(executableName.wstring()));
  REQUIRE(dedup::isIntrinsicProtectedRootFilesystemPath(
    std::filesystem::path(
      QDir::toNativeSeparators(aliasExecutable).toStdWString()),
    true));
  bool followedIntoApplicationDirectory = false;
  const auto parentResult = dedup::NativeDirectoryWalker::walk(
    parent,
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.name == executableName)
      {
        followedIntoApplicationDirectory = true;
      }
    });

  bool followedFromDirectJunction = false;
  const auto directResult = dedup::NativeDirectoryWalker::walk(
    junction,
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.name == executableName)
      {
        followedFromDirectJunction = true;
      }
    });

  REQUIRE(parentResult.completed());
  // The intrinsic policy may reject the alias before the generic walker
  // callback sees it.  Either outcome is safe; the target must never be
  // traversed and the direct alias must remain non-authorizable.
  REQUIRE(
    parentResult.statistics.reparseDirectoriesSkipped >= 1U
    || parentResult.statistics.intrinsicDirectoriesSkipped >= 1U);
  REQUIRE(!followedIntoApplicationDirectory);
  REQUIRE(directResult.status == dedup::NativeDirectoryWalkStatus::Failed);
  REQUIRE(directResult.error.has_value());
  REQUIRE(directResult.error->operation == dedup::NativeDirectoryWalkOperation::InspectRoot);
  REQUIRE(!followedFromDirectJunction);
#else
  throw TestSkipped("Application-directory junction aliases are Windows-only.");
#endif
}

void workDequeUsesOwnerLifoAndThiefFifo()
{
  dedup::NativeDirectoryWorkDeque deque(2U);
  REQUIRE(deque.maxPendingDirectories() == 2U);
  REQUIRE(deque.tryPushLocal("first"));
  REQUIRE(deque.tryPushLocal("second"));
  REQUIRE(!deque.tryPushLocal("overflow"));
  REQUIRE(deque.size() == 2U);

  const auto local = deque.popLocal();
  REQUIRE(local.has_value());
  REQUIRE(*local == std::filesystem::path("second"));
  const auto stolen = deque.trySteal();
  REQUIRE(stolen.has_value());
  REQUIRE(*stolen == std::filesystem::path("first"));
  REQUIRE(deque.empty());

  dedup::NativeDirectoryWorkDeque zeroBound(0U);
  REQUIRE(!zeroBound.tryPushLocal("never-queued"));
  REQUIRE(zeroBound.empty());
}

void pendingBoundUsesInlineFallback()
{
  TemporaryDirectory temporary;
  constexpr std::uint32_t kBranches = 5U;
  for (std::uint32_t branch = 0U; branch < kBranches; ++branch)
  {
    const std::filesystem::path branchPath =
      temporary.path() / ("branch-" + std::to_string(branch));
    const std::filesystem::path nestedPath = branchPath / "nested";
    createDirectory(branchPath);
    createDirectory(nestedPath);
    writeFile(nestedPath / ("leaf-" + std::to_string(branch) + ".bin"), "leaf");
  }

  const auto runWithBound = [&](const std::size_t bound) {
    std::uint32_t files = 0U;
    const auto result = dedup::NativeDirectoryWalker::walk(
      temporary.path(),
      [&](const dedup::NativeDirectoryEntry& entry) {
        if (!entry.isDirectory())
        {
          ++files;
        }
      },
      {},
      dedup::NativeDirectoryWalkOptions{bound});
    REQUIRE(result.completed());
    REQUIRE(files == kBranches);
    REQUIRE(result.statistics.peakPendingDirectories <= bound);
    REQUIRE(result.statistics.inlineDirectoryFallbacks > 0U);
    return result.statistics;
  };

  const auto oneBound = runWithBound(1U);
  REQUIRE(oneBound.peakPendingDirectories == 1U);
  const auto zeroBound = runWithBound(0U);
  REQUIRE(zeroBound.peakPendingDirectories == 0U);
  REQUIRE(zeroBound.inlineDirectoryFallbacks >= kBranches);
}

void doesNotTraverseDirectoryReparsePoints()
{
  TemporaryDirectory temporary;
  const std::filesystem::path walkRoot = temporary.path() / "walk-root";
  const std::filesystem::path target = temporary.path() / "outside-target";
  const std::filesystem::path link = walkRoot / "directory-link";
  createDirectory(walkRoot);
  createDirectory(target);
  writeFile(target / "outside-sentinel.bin", "outside");

  std::string failure;
  if (!createDirectorySymlink(target, link, failure))
  {
    throw TestSkipped(failure);
  }

  bool sawLink = false;
  bool sawSentinel = false;
  const auto result =
    dedup::NativeDirectoryWalker::walk(walkRoot, [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.name == std::filesystem::path("directory-link"))
      {
        sawLink = true;
        REQUIRE(entry.isReparsePoint());
      }
      if (entry.name == std::filesystem::path("outside-sentinel.bin"))
      {
        sawSentinel = true;
      }
    });

  REQUIRE(result.completed());
  REQUIRE(sawLink);
  REQUIRE(!sawSentinel);
  REQUIRE(result.statistics.reparseDirectoriesSkipped == 1U);

  dedup::NativeDirectoryWalkOptions cloudReadOptions;
  cloudReadOptions.reparseAccess = dedup::ReparseAccessPolicy::AllowCloudReadTraversal;
  bool cloudEscaped = false;
  const auto cloudResult = dedup::NativeDirectoryWalker::walk(
    walkRoot, [&](const dedup::NativeDirectoryEntry& entry) {
      cloudEscaped = cloudEscaped || entry.name == std::filesystem::path("outside-sentinel.bin");
    }, {}, cloudReadOptions);
  REQUIRE(cloudResult.completed());
  REQUIRE(!cloudEscaped);
  REQUIRE(cloudResult.statistics.reparseDirectoriesSkipped == 1U);

  const auto rootResult =
    dedup::NativeDirectoryWalker::walk(link, [](const dedup::NativeDirectoryEntry&) {});
  REQUIRE(rootResult.status == dedup::NativeDirectoryWalkStatus::Failed);
  REQUIRE(rootResult.error.has_value());
  REQUIRE(rootResult.error->operation == dedup::NativeDirectoryWalkOperation::InspectRoot);
}

void parallelTraversalStaysBoundedAndUsesWorkers()
{
  TemporaryDirectory temporary;
  constexpr std::uint32_t kBranches = 32U;
  for (std::uint32_t branch = 0U; branch < kBranches; ++branch)
  {
    const std::filesystem::path branchPath =
      temporary.path() / ("parallel-" + std::to_string(branch));
    createDirectory(branchPath);
    writeFile(branchPath / "leaf.bin", "parallel");
  }

  std::atomic_uint32_t files = 0U;
  std::mutex threadMutex;
  std::set<std::thread::id> callbackThreads;
  const auto result = dedup::NativeDirectoryWalker::walk(
    temporary.path(),
    [&](const dedup::NativeDirectoryEntry& entry) {
      {
        const std::scoped_lock lock(threadMutex);
        callbackThreads.insert(std::this_thread::get_id());
      }
      if (!entry.isDirectory())
      {
        files.fetch_add(1U);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    },
    {},
    dedup::NativeDirectoryWalkOptions{.maxPendingDirectories = 8U, .workerCount = 4U});

  REQUIRE(result.completed());
  REQUIRE(files.load() == kBranches);
  REQUIRE(result.statistics.peakPendingDirectories <= 8U);
#ifdef _WIN32
  REQUIRE(callbackThreads.size() >= 2U);
#endif
}

void descendFilterPrunesSubtreeBeforeOpeningIt()
{
  TemporaryDirectory temporary;
  const std::filesystem::path included = temporary.path() / "included";
  const std::filesystem::path excluded = temporary.path() / "excluded";
  createDirectory(included);
  createDirectory(excluded);
  writeFile(included / "visible.bin", "visible");
  writeFile(excluded / "hidden.bin", "hidden");

  std::atomic_bool sawVisible = false;
  std::atomic_bool sawHidden = false;
  const auto result = dedup::NativeDirectoryWalker::walk(
    temporary.path(),
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.name == std::filesystem::path("visible.bin"))
      {
        sawVisible.store(true);
      }
      if (entry.name == std::filesystem::path("hidden.bin"))
      {
        sawHidden.store(true);
      }
    },
    {},
    dedup::NativeDirectoryWalkOptions{.maxPendingDirectories = 8U, .workerCount = 4U},
    [](const dedup::NativeDirectoryEntry& entry) {
      return entry.name != std::filesystem::path("excluded");
    });

  REQUIRE(result.completed());
  REQUIRE(sawVisible.load());
  REQUIRE(!sawHidden.load());
}

void authorizedHandleSurvivesRootReplacement()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "authorized";
  const std::filesystem::path movedRoot = temporary.path() / "authorized-moved";
  createDirectory(authorizedRoot);
  writeFile(authorizedRoot / "original.bin", "original");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  REQUIRE(renamePath(authorizedRoot, movedRoot));
  createDirectory(authorizedRoot);
  writeFile(authorizedRoot / "replacement.bin", "replacement");

  bool sawOriginal = false;
  bool sawReplacement = false;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.name == std::filesystem::path("original.bin"))
      {
        sawOriginal = true;
        REQUIRE(entry.relativePath == std::filesystem::path("original.bin"));
        REQUIRE(entry.identity.available);
        REQUIRE(entry.parentIdentity.available);
        REQUIRE(entry.identity.volumeSerial == entry.parentIdentity.volumeSerial);
        REQUIRE(entry.identity.fileId != entry.parentIdentity.fileId);
      }
      if (entry.name == std::filesystem::path("replacement.bin"))
      {
        sawReplacement = true;
      }
    });

  REQUIRE(result.completed());
  REQUIRE(sawOriginal);
  REQUIRE(!sawReplacement);
#else
  throw TestSkipped("Authorized handle traversal is Windows-only.");
#endif
}

void authorizedHandlePinsOpenedParentBeforeCallbackReplacement()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "authorized";
  const std::filesystem::path parent = authorizedRoot / "parent";
  const std::filesystem::path movedParent = authorizedRoot / "parent-moved";
  createDirectory(authorizedRoot);
  createDirectory(parent);
  writeFile(parent / "original-child.bin", "original");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  bool replacementAttempted = false;
  bool sawOriginal = false;
  bool sawReplacement = false;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.relativePath == std::filesystem::path("parent"))
      {
        replacementAttempted = true;
        REQUIRE(renamePath(parent, movedParent));
        createDirectory(parent);
        writeFile(parent / "replacement-child.bin", "replacement");
      }
      if (entry.name == std::filesystem::path("original-child.bin"))
      {
        sawOriginal = true;
      }
      if (entry.name == std::filesystem::path("replacement-child.bin"))
      {
        sawReplacement = true;
      }
    },
    {},
    dedup::NativeDirectoryWalkOptions{.maxPendingDirectories = 0U, .workerCount = 1U});

  REQUIRE(result.completed());
  REQUIRE(replacementAttempted);
  REQUIRE(sawOriginal);
  REQUIRE(!sawReplacement);
#else
  throw TestSkipped("Authorized handle traversal is Windows-only.");
#endif
}

void authorizedHandleRejectsInsertedReparseDirectory()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "authorized";
  const std::filesystem::path outside = temporary.path() / "outside";
  const std::filesystem::path link = authorizedRoot / "inserted-junction";
  createDirectory(authorizedRoot);
  createDirectory(outside);
  writeFile(outside / "outside-sentinel.bin", "outside");
  std::string failure;
  const JunctionCreationStatus junctionStatus = createDirectoryJunction(outside, link, failure);
  if (junctionStatus == JunctionCreationStatus::UnsupportedFilesystem)
  {
    throw TestFailure(failure);
  }
  if (junctionStatus != JunctionCreationStatus::Created)
  {
    throw TestFailure(failure);
  }

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  bool sawLink = false;
  bool sawOutside = false;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.name == std::filesystem::path("inserted-junction"))
      {
        sawLink = true;
        REQUIRE(entry.isReparsePoint());
      }
      if (entry.name == std::filesystem::path("outside-sentinel.bin"))
      {
        sawOutside = true;
      }
    });

  REQUIRE(result.completed());
  REQUIRE(sawLink);
  REQUIRE(!sawOutside);
  REQUIRE(result.statistics.reparseDirectoriesSkipped == 1U);
#else
  throw TestSkipped("Authorized handle traversal is Windows-only.");
#endif
}

void authorizedInaccessibleChildSkipsOnlyThatSubtree()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "access-policy";
  createDirectory(authorizedRoot);
  createDirectory(authorizedRoot / "blocked");
  createDirectory(authorizedRoot / "invalid-directory");
  createDirectory(authorizedRoot / "visible");
  writeFile(authorizedRoot / "blocked" / "hidden.bin", "hidden");
  writeFile(authorizedRoot / "invalid-directory" / "invalid-hidden.bin", "invalid hidden");
  writeFile(authorizedRoot / "invalid-file.bin", "invalid file");
  writeFile(authorizedRoot / "visible" / "visible.bin", "visible");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  dedup::NativeDirectoryWalkOptions options;
  options.maxPendingDirectories = 0U;
  options.childOpenErrorOverrideForTesting =
    [](
      const std::uintptr_t,
      const std::filesystem::path& childPath) -> std::optional<std::error_code> {
    if (childPath.filename() == std::filesystem::path("blocked"))
    {
      return std::error_code(ERROR_ACCESS_DENIED, std::system_category());
    }
    return std::nullopt;
  };
  options.componentValidityOverrideForTesting =
    [](const std::filesystem::path& component) -> std::optional<bool> {
    if (component.native().starts_with(L"invalid-"))
    {
      return false;
    }
    return std::nullopt;
  };

  bool sawVisible = false;
  bool sawHidden = false;
  bool sawInvalid = false;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      sawVisible = sawVisible || entry.name == std::filesystem::path("visible.bin");
      sawHidden = sawHidden || entry.name == std::filesystem::path("hidden.bin");
      sawInvalid = sawInvalid || entry.name.native().starts_with(L"invalid-");
    },
    {},
    options);
  REQUIRE(result.completed());
  REQUIRE(sawVisible);
  REQUIRE(!sawHidden);
  REQUIRE(!sawInvalid);
  REQUIRE(result.statistics.inaccessibleDirectoriesSkipped == 1U);
  REQUIRE(result.statistics.invalidNameEntriesSkipped == 2U);

  options.childOpenErrorOverrideForTesting =
    [](
      const std::uintptr_t,
      const std::filesystem::path& childPath) -> std::optional<std::error_code> {
    if (childPath.filename() == std::filesystem::path("blocked"))
    {
      return std::error_code(ERROR_INVALID_DATA, std::system_category());
    }
    return std::nullopt;
  };
  options.componentValidityOverrideForTesting = {};
  const auto unexpectedChildFailure = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [](const dedup::NativeDirectoryEntry&) {},
    {},
    options);
  REQUIRE(unexpectedChildFailure.completed());
  REQUIRE(unexpectedChildFailure.statistics.identityChangedDirectoriesSkipped == 1U);

  options.metadataOnlyChildren = true;
  options.reparseAccess = dedup::ReparseAccessPolicy::AllowCloudReadTraversal;
  unsigned childOpens = 0;
  options.childOpenErrorOverrideForTesting =
    [&](std::uintptr_t, const std::filesystem::path&) -> std::optional<std::error_code> {
      ++childOpens;
      return std::error_code(ERROR_ACCESS_DENIED, std::system_category());
    };
  bool sawBlockedMetadata = false;
  bool descended = false;
  const auto metadataPage = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()), extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      sawBlockedMetadata = sawBlockedMetadata || entry.name == std::filesystem::path("blocked");
      descended = descended || entry.name == std::filesystem::path("visible.bin");
    }, {}, options);
  REQUIRE(metadataPage.completed());
  REQUIRE(sawBlockedMetadata);
  REQUIRE(!descended);
  REQUIRE(childOpens == 0);
#else
  throw TestSkipped("Authorized inaccessible-directory handling is Windows-only.");
#endif
}

void authorizedDeferredMetadataFailureSkipsOnlyThatSubtree()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "deferred-policy";
  createDirectory(authorizedRoot);
  createDirectory(authorizedRoot / "deferred-blocked");
  createDirectory(authorizedRoot / "visible");
  writeFile(authorizedRoot / "deferred-blocked" / "hidden.bin", "hidden");
  writeFile(authorizedRoot / "visible" / "visible.bin", "visible");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  int blockedOpenCount = 0;
  dedup::NativeDirectoryWalkOptions options;
  options.maxPendingDirectories = 0U;
  options.childOpenErrorOverrideForTesting =
    [&](
      const std::uintptr_t,
      const std::filesystem::path& childPath) -> std::optional<std::error_code> {
    if (childPath.filename() != std::filesystem::path("deferred-blocked"))
    {
      return std::nullopt;
    }
    ++blockedOpenCount;
    return blockedOpenCount >= 2 ? std::optional<std::error_code>(
                                     std::error_code(ERROR_INVALID_DATA, std::system_category()))
                                 : std::nullopt;
  };

  bool sawVisible = false;
  bool sawHidden = false;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      sawVisible = sawVisible || entry.name == std::filesystem::path("visible.bin");
      sawHidden = sawHidden || entry.name == std::filesystem::path("hidden.bin");
    },
    {},
    options);

  REQUIRE(result.completed());
  REQUIRE(blockedOpenCount == 2);
  REQUIRE(sawVisible);
  REQUIRE(!sawHidden);
  REQUIRE(result.statistics.identityChangedDirectoriesSkipped == 1U);
#else
  throw TestSkipped("Authorized deferred metadata failure handling is Windows-only.");
#endif
}

void authorizedHandlePreservesCaseSensitiveSiblings()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "case-sensitive";
  createDirectory(authorizedRoot);
  if (!enableCaseSensitiveNames(authorizedRoot))
  {
    throw TestFailure(
      "Per-directory case sensitivity could not be enabled: " + std::to_string(GetLastError()));
  }
  writeFile(authorizedRoot / "Sibling.bin", "upper");
  writeFile(authorizedRoot / "sibling.bin", "lower");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  std::set<std::wstring> names;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) { names.insert(entry.name.native()); });

  REQUIRE(result.completed());
  REQUIRE(names.contains(L"Sibling.bin"));
  REQUIRE(names.contains(L"sibling.bin"));
#else
  throw TestSkipped("Authorized handle traversal is Windows-only.");
#endif
}

void authorizedNestedCaseSensitiveDirectoryIsSkippedForV5()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "case-sensitive-nested";
  const std::filesystem::path nested = authorizedRoot / "nested";
  createDirectory(authorizedRoot);
  createDirectory(nested);
  if (!enableCaseSensitiveNames(nested))
  {
    throw TestFailure(
      "Nested per-directory case sensitivity could not be enabled: "
      + std::to_string(GetLastError()));
  }
  writeFile(nested / "Sibling.bin", "upper");
  writeFile(nested / "sibling.bin", "lower");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  bool sawNested = false;
  bool sawDescendant = false;
  dedup::NativeDirectoryWalkOptions options;
  options.rejectCaseSensitiveDirectories = true;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      sawNested = sawNested || entry.relativePath == std::filesystem::path("nested");
      sawDescendant =
        sawDescendant || entry.relativePath.parent_path() == std::filesystem::path("nested");
    },
    {},
    options);
  REQUIRE(result.completed());
  REQUIRE(sawNested);
  REQUIRE(!sawDescendant);
  REQUIRE(result.statistics.caseSensitiveDirectoriesObserved == 1U);
  REQUIRE(result.statistics.caseSensitiveDirectoriesSkipped == 1U);
#else
  throw TestSkipped("Nested case-sensitive directory handling is Windows-only.");
#endif
}

void authorizedUnsupportedCaseInfoFallsBackOnlyOnInsensitiveVolume()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "case-query-compat";
  createDirectory(authorizedRoot);
  createDirectory(authorizedRoot / "child");
  writeFile(authorizedRoot / "child" / "leaf.bin", "compatible");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  dedup::NativeDirectoryWalkOptions options;
  options.caseSensitivityQueryOverride = [](const std::uintptr_t, bool&, std::error_code& error) {
    error = std::error_code(ERROR_INVALID_PARAMETER, std::system_category());
    return false;
  };
  options.volumeCaseSensitiveLookupQueryOverride =
    [](const std::uintptr_t, bool& supported, std::error_code& error) {
      supported = false;
      error.clear();
      return true;
    };

  bool sawLeaf = false;
  const auto compatible = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      sawLeaf = sawLeaf || entry.name == std::filesystem::path("leaf.bin");
    },
    {},
    options);
  REQUIRE(compatible.completed());
  REQUIRE(sawLeaf);

  options.volumeCaseSensitiveLookupQueryOverride =
    [](const std::uintptr_t, bool& supported, std::error_code& error) {
      supported = true;
      error.clear();
      return true;
    };
  const auto capableVolume = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [](const dedup::NativeDirectoryEntry&) {},
    {},
    options);
  REQUIRE(capableVolume.status == dedup::NativeDirectoryWalkStatus::Failed);
  REQUIRE(capableVolume.error.has_value());
  REQUIRE(capableVolume.error->operation == dedup::NativeDirectoryWalkOperation::ReadMetadata);
  REQUIRE(capableVolume.error->errorCode.value() == ERROR_INVALID_PARAMETER);
#else
  throw TestSkipped("Authorized handle traversal is Windows-only.");
#endif
}

void authorizedLegacyMetadataScansNonReparseCapableVolume()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "legacy-metadata";
  createDirectory(authorizedRoot);
  createDirectory(authorizedRoot / "child");
  writeFile(authorizedRoot / "child" / "leaf.bin", "legacy identity");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  BY_HANDLE_FILE_INFORMATION rootLegacy{};
  REQUIRE(GetFileInformationByHandle(rootHandle.get(), &rootLegacy) != FALSE);

  dedup::NativeDirectoryWalkOptions options;
  options.extendedMetadataErrorOverrideForTesting = ERROR_INVALID_PARAMETER;
  options.extendedDirectoryErrorOverrideForTesting = ERROR_INVALID_PARAMETER;
  int volumeCapabilityQueries = 0;
  options.volumeReparsePointSupportQueryOverride =
    [&](const std::uintptr_t, bool& supported, std::error_code& error) {
      ++volumeCapabilityQueries;
      supported = false;
      error.clear();
      return true;
    };

  bool sawLeaf = false;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.relativePath != std::filesystem::path("child") / "leaf.bin")
      {
        return;
      }
      sawLeaf = true;
      REQUIRE(entry.identity.available);
      REQUIRE(entry.parentIdentity.available);
      REQUIRE(entry.identity.volumeSerial == rootLegacy.dwVolumeSerialNumber);
      REQUIRE(entry.parentIdentity.volumeSerial == rootLegacy.dwVolumeSerialNumber);
      REQUIRE(entry.identity.fileId != entry.parentIdentity.fileId);
      for (std::size_t index = sizeof(std::uint64_t); index < entry.identity.fileId.size(); ++index)
      {
        REQUIRE(entry.identity.fileId[index] == std::byte{});
        REQUIRE(entry.parentIdentity.fileId[index] == std::byte{});
      }
    },
    {},
    options);

  REQUIRE(result.completed());
  REQUIRE(sawLeaf);
  REQUIRE(volumeCapabilityQueries >= 4);
#else
  throw TestSkipped("Legacy authorized metadata compatibility is Windows-only.");
#endif
}

void authorizedLegacyMetadataFallbackFailsClosed()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "legacy-denied";
  createDirectory(authorizedRoot);
  writeFile(authorizedRoot / "leaf.bin", "denied");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());

  dedup::NativeDirectoryWalkOptions options;
  options.extendedMetadataErrorOverrideForTesting = ERROR_INVALID_PARAMETER;
  options.extendedDirectoryErrorOverrideForTesting = ERROR_INVALID_PARAMETER;
  options.volumeReparsePointSupportQueryOverride =
    [](const std::uintptr_t, bool& supported, std::error_code& error) {
      supported = true;
      error.clear();
      return true;
    };
  const auto reparseCapable = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [](const dedup::NativeDirectoryEntry&) {},
    {},
    options);
  REQUIRE(reparseCapable.status == dedup::NativeDirectoryWalkStatus::Failed);
  REQUIRE(reparseCapable.error.has_value());
  REQUIRE(reparseCapable.error->operation == dedup::NativeDirectoryWalkOperation::InspectRoot);
  REQUIRE(reparseCapable.error->errorCode.value() == ERROR_INVALID_PARAMETER);

  int capabilityQueries = 0;
  options.extendedMetadataErrorOverrideForTesting = ERROR_ACCESS_DENIED;
  options.volumeReparsePointSupportQueryOverride =
    [&](const std::uintptr_t, bool& supported, std::error_code& error) {
      ++capabilityQueries;
      supported = false;
      error.clear();
      return true;
    };
  const auto accessDenied = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [](const dedup::NativeDirectoryEntry&) {},
    {},
    options);
  REQUIRE(accessDenied.status == dedup::NativeDirectoryWalkStatus::Failed);
  REQUIRE(accessDenied.error.has_value());
  REQUIRE(accessDenied.error->operation == dedup::NativeDirectoryWalkOperation::InspectRoot);
  REQUIRE(accessDenied.error->errorCode.value() == ERROR_ACCESS_DENIED);
  REQUIRE(capabilityQueries == 0);
#else
  throw TestSkipped("Legacy metadata fail-closed checks are Windows-only.");
#endif
}

void authorizedCaseSensitivityChangeDuringEnumerationFailsClosed()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "case-transition";
  createDirectory(authorizedRoot);
  writeFile(authorizedRoot / "leaf.bin", "case transition");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  int queryCount = 0;
  dedup::NativeDirectoryWalkOptions options;
  options.rejectCaseSensitiveDirectories = true;
  options.caseSensitivityQueryOverride =
    [&](const std::uintptr_t, bool& enabled, std::error_code& error) {
      ++queryCount;
      enabled = queryCount >= 2;
      error.clear();
      return true;
    };

  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [](const dedup::NativeDirectoryEntry&) {},
    {},
    options);
  REQUIRE(result.status == dedup::NativeDirectoryWalkStatus::Failed);
  REQUIRE(queryCount >= 2);
  REQUIRE(result.error.has_value());
  REQUIRE(result.error->operation == dedup::NativeDirectoryWalkOperation::ReadMetadata);
#else
  throw TestSkipped("Authorized case-sensitivity transition regression is Windows-only.");
#endif
}

void authorizedTraversalBoundsOpenHandlesAndCancels()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "handle-soak";
  createDirectory(authorizedRoot);
  constexpr std::uint32_t kBranches = 512U;
  for (std::uint32_t branch = 0U; branch < kBranches; ++branch)
  {
    const std::filesystem::path directory = authorizedRoot / ("branch-" + std::to_string(branch));
    createDirectory(directory);
    writeFile(directory / "leaf.bin", "bounded");
  }

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  DWORD baselineHandles = 0U;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &baselineHandles) != FALSE);
  std::atomic_bool cancel = false;
  std::uint32_t visited = 0U;
  DWORD peakHandles = baselineHandles;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry&) {
      DWORD currentHandles = 0U;
      REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &currentHandles) != FALSE);
      peakHandles = std::max(peakHandles, currentHandles);
      if (++visited >= 96U)
      {
        cancel.store(true);
      }
    },
    [&]() { return cancel.load(); },
    dedup::NativeDirectoryWalkOptions{.maxPendingDirectories = 4096U, .workerCount = 1U});

  REQUIRE(result.status == dedup::NativeDirectoryWalkStatus::Cancelled);
  REQUIRE(peakHandles <= baselineHandles + 80U);
  DWORD finalHandles = 0U;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &finalHandles) != FALSE);
  REQUIRE(finalHandles <= baselineHandles + 4U);
#else
  throw TestSkipped("Authorized handle traversal is Windows-only.");
#endif
}

void authorizedTraversalUsesDiskFrontierBeyondHandleDepth()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "deep-disk-frontier";
  createDirectory(authorizedRoot);
  std::filesystem::path deep = authorizedRoot / "z-deep";
  createDirectory(deep);
  for (std::uint32_t level = 0U; level < 48U; ++level)
  {
    deep /= "z-next";
    createDirectory(deep);
  }
  writeFile(deep / "leaf.bin", "deep frontier");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  DWORD baselineHandles = 0U;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &baselineHandles) != FALSE);
  DWORD peakHandles = baselineHandles;
  std::uint32_t leafCount = 0U;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      DWORD currentHandles = 0U;
      REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &currentHandles) != FALSE);
      peakHandles = std::max(peakHandles, currentHandles);
      if (entry.name == std::filesystem::path("leaf.bin"))
      {
        ++leafCount;
        REQUIRE(!entry.isDirectory());
        REQUIRE(entry.relativePath.filename() == std::filesystem::path("leaf.bin"));
      }
    },
    {},
    dedup::NativeDirectoryWalkOptions{.maxPendingDirectories = 0U, .workerCount = 1U});

  REQUIRE(result.completed());
  REQUIRE(!result.error.has_value());
  REQUIRE(leafCount == 1U);
  REQUIRE(result.statistics.directoriesOpened == 50U);
  REQUIRE(result.statistics.inlineDirectoryFallbacks == 0U);
  REQUIRE(result.statistics.spilledDirectories == 49U);
  REQUIRE(result.statistics.peakSpilledDirectories == 1U);
  REQUIRE(result.statistics.frontierSpoolPeakBytes > 0U);
  REQUIRE(result.statistics.peakPendingDirectories == 0U);
  REQUIRE(peakHandles <= baselineHandles + 8U);
  DWORD finalHandles = 0U;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &finalHandles) != FALSE);
  REQUIRE(finalHandles <= baselineHandles + 4U);
#else
  throw TestSkipped("Authorized handle traversal is Windows-only.");
#endif
}

void authorizedTraversalSpillsWideFrontierWithoutDroppingSubtrees()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "wide-disk-frontier";
  createDirectory(authorizedRoot);
  constexpr std::uint32_t kBranches = 64U;
  for (std::uint32_t branch = 0U; branch < kBranches; ++branch)
  {
    const std::filesystem::path directory = authorizedRoot / ("branch-" + std::to_string(branch));
    createDirectory(directory);
    writeFile(directory / "leaf.bin", "wide frontier");
  }

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  DWORD baselineHandles = 0U;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &baselineHandles) != FALSE);
  DWORD peakHandles = baselineHandles;
  std::uint32_t leaves = 0U;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      DWORD currentHandles = 0U;
      REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &currentHandles) != FALSE);
      peakHandles = std::max(peakHandles, currentHandles);
      if (!entry.isDirectory() && entry.name == std::filesystem::path("leaf.bin"))
      {
        ++leaves;
      }
    },
    {},
    dedup::NativeDirectoryWalkOptions{.maxPendingDirectories = 2U, .workerCount = 1U});

  REQUIRE(result.completed());
  REQUIRE(!result.error.has_value());
  REQUIRE(leaves == kBranches);
  REQUIRE(result.statistics.inlineDirectoryFallbacks == 0U);
  REQUIRE(result.statistics.spilledDirectories >= kBranches - 2U);
  REQUIRE(result.statistics.peakSpilledDirectories > 0U);
  REQUIRE(result.statistics.frontierSpoolPeakBytes > 0U);
  REQUIRE(result.statistics.peakPendingDirectories <= 2U);
  REQUIRE(peakHandles <= baselineHandles + 8U);
  DWORD finalHandles = 0U;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &finalHandles) != FALSE);
  REQUIRE(finalHandles <= baselineHandles + 4U);
#else
  throw TestSkipped("Authorized handle traversal is Windows-only.");
#endif
}

void authorizedTraversalPreservesLifoAcrossHotAndColdFrontier()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "ordered-disk-frontier";
  createDirectory(authorizedRoot);
  constexpr std::uint32_t kBranches = 6U;
  for (std::uint32_t branch = 0U; branch < kBranches; ++branch)
  {
    const std::filesystem::path directory = authorizedRoot / ("branch-" + std::to_string(branch));
    createDirectory(directory);
    writeFile(directory / "leaf.bin", "ordered frontier");
  }

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  std::vector<std::filesystem::path> discovered;
  std::vector<std::filesystem::path> visited;
  dedup::NativeDirectoryWalkOptions options;
  options.maxPendingDirectories = 2U;
  options.workerCount = 1U;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.isDirectory() && entry.relativePath.parent_path().empty())
      {
        visited.push_back(entry.relativePath);
      }
    },
    {},
    options,
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.isDirectory() && entry.relativePath.parent_path().empty())
      {
        discovered.push_back(entry.relativePath);
      }
      return true;
    });

  const std::vector<std::filesystem::path> expected(discovered.rbegin(), discovered.rend());
  REQUIRE(result.completed());
  REQUIRE(discovered.size() == kBranches);
  REQUIRE(visited == expected);
  REQUIRE(result.statistics.peakPendingDirectories == 2U);
  REQUIRE(result.statistics.spilledDirectories >= kBranches - 2U);
  REQUIRE(result.statistics.peakSpilledDirectories > 0U);
#else
  throw TestSkipped("Authorized frontier ordering is Windows-only.");
#endif
}

void authorizedTraversalCancelsDuringDeferredReopen()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "cancel-disk-frontier";
  createDirectory(authorizedRoot);
  createDirectory(authorizedRoot / "deferred-child");
  writeFile(authorizedRoot / "deferred-child" / "leaf.bin", "cancel frontier");

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  DWORD baselineHandles = 0U;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &baselineHandles) != FALSE);
  std::atomic_bool cancel = false;
  std::uint32_t childOpenCount = 0U;
  std::uint32_t callbacks = 0U;
  dedup::NativeDirectoryWalkOptions options;
  options.maxPendingDirectories = 0U;
  options.workerCount = 1U;
  options.childOpenErrorOverrideForTesting =
    [&](
      const std::uintptr_t,
      const std::filesystem::path& childPath) -> std::optional<std::error_code> {
    if (childPath.filename() == std::filesystem::path("deferred-child"))
    {
      ++childOpenCount;
      if (childOpenCount == 2U)
      {
        cancel.store(true);
      }
    }
    return std::nullopt;
  };

  const auto started = std::chrono::steady_clock::now();
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry&) { ++callbacks; },
    [&]() { return cancel.load(); },
    options);
  const auto elapsed = std::chrono::steady_clock::now() - started;

  REQUIRE(result.status == dedup::NativeDirectoryWalkStatus::Cancelled);
  REQUIRE(!result.error.has_value());
  REQUIRE(childOpenCount == 2U);
  REQUIRE(callbacks == 0U);
  REQUIRE(result.statistics.spilledDirectories == 1U);
  REQUIRE(elapsed < std::chrono::milliseconds(500));
  DWORD finalHandles = 0U;
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &finalHandles) != FALSE);
  REQUIRE(finalHandles <= baselineHandles + 4U);
#else
  throw TestSkipped("Authorized deferred-reopen cancellation is Windows-only.");
#endif
}

void authorizedTraversalSpillsAtPendingByteAdmissionLimit()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "byte-bounded-frontier";
  createDirectory(authorizedRoot);
  constexpr std::uint32_t kBranches = 16U;
  for (std::uint32_t branch = 0U; branch < kBranches; ++branch)
  {
    const std::filesystem::path directory = authorizedRoot / ("branch-" + std::to_string(branch));
    createDirectory(directory);
    writeFile(directory / "leaf.bin", "byte bounded frontier");
  }

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  std::uint32_t leaves = 0U;
  dedup::NativeDirectoryWalkOptions options;
  options.maxPendingDirectories = 64U;
  options.maxPendingDirectoryBytes = 1U;
  options.workerCount = 1U;
  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (!entry.isDirectory() && entry.name == std::filesystem::path("leaf.bin"))
      {
        ++leaves;
      }
    },
    {},
    options);

  REQUIRE(result.completed());
  REQUIRE(leaves == kBranches);
  REQUIRE(result.statistics.peakPendingDirectoryBytes <= options.maxPendingDirectoryBytes);
  REQUIRE(result.statistics.peakPendingDirectories == 0U);
  REQUIRE(result.statistics.spilledDirectories == kBranches);
  REQUIRE(result.statistics.peakSpilledDirectories == kBranches);
  REQUIRE(result.statistics.frontierSpoolPeakBytes > 0U);
#else
  throw TestSkipped("Authorized frontier byte admission is Windows-only.");
#endif
}

void authorizedTraversalRollsBackEvictedHotRecordsAfterFinalMetadataFailure()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path authorizedRoot = temporary.path() / "rollback-disk-frontier";
  createDirectory(authorizedRoot);
  constexpr std::uint32_t kRootDirectories = 4U;
  for (std::uint32_t index = 0U; index < kRootDirectories; ++index)
  {
    createDirectory(authorizedRoot / ("candidate-" + std::to_string(index)));
  }

  ScopedHandle rootHandle = openDirectoryHandle(authorizedRoot);
  REQUIRE(rootHandle.valid());
  std::vector<std::filesystem::path> initialRootOrder;
  const auto discovery = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [](const dedup::NativeDirectoryEntry&) {},
    {},
    {},
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.isDirectory() && entry.relativePath.parent_path().empty())
      {
        initialRootOrder.push_back(entry.relativePath);
      }
      return false;
    });
  REQUIRE(discovery.completed());
  REQUIRE(initialRootOrder.size() == kRootDirectories);

  const std::filesystem::path failingRelativePath = initialRootOrder.back();
  const std::filesystem::path failingDirectory = authorizedRoot / failingRelativePath;
  constexpr std::uint32_t kQueuedChildren = 6U;
  constexpr std::uint32_t kFinalMetadataQuery = kQueuedChildren + 2U;
  for (std::uint32_t index = 0U; index < kQueuedChildren; ++index)
  {
    const std::filesystem::path child = failingDirectory / ("queued-" + std::to_string(index));
    createDirectory(child);
    writeFile(child / "rolled-back.bin", "rollback");
  }
  for (const std::filesystem::path& relativePath : initialRootOrder)
  {
    if (relativePath != failingRelativePath)
    {
      writeFile(authorizedRoot / relativePath / "visible.bin", "visible");
    }
  }
  const dedup::NativeDirectoryIdentity failingIdentity = legacyIdentityForPath(failingDirectory);

  std::uint32_t failingMetadataQueries = 0U;
  std::vector<std::filesystem::path> secondRootOrder;
  std::vector<std::filesystem::path> visitedRootDirectories;
  std::uint32_t visibleLeaves = 0U;
  std::uint32_t rolledBackDirectoriesVisited = 0U;
  std::uint32_t rolledBackLeavesVisited = 0U;
  dedup::NativeDirectoryWalkOptions options;
  options.maxPendingDirectories = 2U;
  options.workerCount = 1U;
  options.caseSensitivityQueryOverride =
    [&](const std::uintptr_t handleValue, bool& enabled, std::error_code& error) {
      BY_HANDLE_FILE_INFORMATION information{};
      if (GetFileInformationByHandle(reinterpret_cast<HANDLE>(handleValue), &information) == FALSE)
      {
        error = std::error_code(static_cast<int>(GetLastError()), std::system_category());
        return false;
      }
      const std::uint64_t fileId = (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32U)
                                   | static_cast<std::uint64_t>(information.nFileIndexLow);
      const bool isFailingDirectory =
        information.dwVolumeSerialNumber == failingIdentity.volumeSerial
        && std::memcmp(failingIdentity.fileId.data(), &fileId, sizeof(fileId)) == 0;
      enabled = false;
      error.clear();
      if (!isFailingDirectory)
      {
        return true;
      }
      ++failingMetadataQueries;
      // The start query is followed by one parent case-policy query per child;
      // the next query is the final post-enumeration metadata check.
      if (failingMetadataQueries == kFinalMetadataQuery)
      {
        error = std::error_code(ERROR_INVALID_DATA, std::system_category());
        return false;
      }
      return true;
    };

  const auto result = dedup::NativeDirectoryWalker::walkAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(authorizedRoot),
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.isDirectory() && entry.relativePath.parent_path().empty())
      {
        visitedRootDirectories.push_back(entry.relativePath);
      }
      if (entry.isDirectory() && entry.relativePath.parent_path() == failingRelativePath)
      {
        ++rolledBackDirectoriesVisited;
      }
      if (entry.name == std::filesystem::path("visible.bin"))
      {
        ++visibleLeaves;
      }
      if (entry.name == std::filesystem::path("rolled-back.bin"))
      {
        ++rolledBackLeavesVisited;
      }
    },
    {},
    options,
    [&](const dedup::NativeDirectoryEntry& entry) {
      if (entry.isDirectory() && entry.relativePath.parent_path().empty())
      {
        secondRootOrder.push_back(entry.relativePath);
      }
      return true;
    });

  REQUIRE(result.completed());
  REQUIRE(secondRootOrder == initialRootOrder);
  REQUIRE(failingMetadataQueries == kFinalMetadataQuery);
  REQUIRE(visitedRootDirectories.size() == kRootDirectories);
  for (const std::filesystem::path& relativePath : initialRootOrder)
  {
    REQUIRE(std::ranges::count(visitedRootDirectories, relativePath) == 1);
  }
  REQUIRE(visibleLeaves == kRootDirectories - 1U);
  REQUIRE(rolledBackDirectoriesVisited == 0U);
  REQUIRE(rolledBackLeavesVisited == 0U);
  REQUIRE(result.statistics.identityChangedDirectoriesSkipped == 1U);
  REQUIRE(result.statistics.spilledDirectories >= kRootDirectories - 1U);
#else
  throw TestSkipped("Authorized frontier rollback is Windows-only.");
#endif
}

void authorizedSessionYieldsFlatDirectoriesAndOwnsExactLease()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  std::filesystem::create_directory(root);
  constexpr std::size_t kFiles = 17U;
  std::set<std::filesystem::path> expected;
  for (std::size_t index = 0U; index < kFiles; ++index)
  {
    const std::filesystem::path path = root / ("candidate-" + std::to_string(index) + ".jpg");
    writeFile(path, "candidate " + std::to_string(index));
    expected.insert(path.filename());
  }
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_int invalidLeaseReleases = 0;
  {
    auto owner = std::shared_ptr<int>(new int(1), [&](int* value) {
      delete value;
      invalidLeaseReleases.fetch_add(1, std::memory_order_relaxed);
    });
    auto invalidLease = dedup::NativeDirectoryWalker::AuthorizedHandleLease::own(
      dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount - 1U, owner);
    owner.reset();
    auto rejected = dedup::NativeDirectoryWalker::beginAuthorizedRoot(
      reinterpret_cast<std::uintptr_t>(rootHandle.get()),
      extendedPath(root),
      std::move(invalidLease));
    REQUIRE(!rejected.has_value());
  }
  REQUIRE(invalidLeaseReleases.load(std::memory_order_relaxed) == 1);

  std::atomic_int leaseReleases = 0;
  std::set<std::filesystem::path> visited;
  std::size_t yields = 0U;
  {
    auto owner = std::shared_ptr<int>(new int(1), [&](int* value) {
      delete value;
      leaseReleases.fetch_add(1, std::memory_order_relaxed);
    });
    auto handleLease = dedup::NativeDirectoryWalker::AuthorizedHandleLease::own(
      dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount, owner);
    owner.reset();
    auto opened = dedup::NativeDirectoryWalker::beginAuthorizedRoot(
      reinterpret_cast<std::uintptr_t>(rootHandle.get()),
      extendedPath(root),
      std::move(handleLease));
    REQUIRE(opened.has_value());
    REQUIRE(leaseReleases.load(std::memory_order_relaxed) == 0);

    dedup::NativeDirectoryWalker::AuthorizedAdvanceResult advanced;
    do
    {
      advanced = opened->advance(
        [&](const dedup::NativeDirectoryEntry& entry) {
          if (!entry.isDirectory())
          {
            REQUIRE(visited.insert(entry.path.filename()).second);
          }
        },
        {},
        dedup::NativeDirectoryWalker::AuthorizedWalkQuantum{
          .maxEntries = 3U, .maxDirectories = 1U});
      REQUIRE(advanced.quantumEntries <= 3U);
      REQUIRE(advanced.quantumDirectories <= 1U);
      if (advanced.status == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Yielded)
      {
        ++yields;
        REQUIRE(leaseReleases.load(std::memory_order_relaxed) == 0);
      }
    } while (advanced.status == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Yielded);
    REQUIRE(advanced.status == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
    REQUIRE(advanced.statistics.entriesVisited == kFiles);
    REQUIRE(
      opened->advance({}).status
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
    REQUIRE(leaseReleases.load(std::memory_order_relaxed) == 0);
  }
  REQUIRE(yields >= 5U);
  REQUIRE(visited == expected);
  REQUIRE(leaseReleases.load(std::memory_order_relaxed) == 1);
#else
  throw TestSkipped("Authorized resumable traversal is Windows-only.");
#endif
}

void authorizedSessionBoundsColdFrontierAndReleasesAfterCancellation()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  std::filesystem::create_directory(root);
  for (std::size_t index = 0U; index < 8U; ++index)
  {
    std::filesystem::create_directory(root / ("child-" + std::to_string(index)));
  }
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_int leaseReleases = 0;
  {
    auto owner = std::shared_ptr<int>(new int(1), [&](int* value) {
      delete value;
      leaseReleases.fetch_add(1, std::memory_order_relaxed);
    });
    auto handleLease = dedup::NativeDirectoryWalker::AuthorizedHandleLease::own(
      dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount, owner);
    owner.reset();
    dedup::NativeDirectoryWalkOptions options;
    options.maxPendingDirectories = 0U;
    options.maxPendingDirectoryBytes = 0U;
    options.maxFrontierSpoolBytes = 1U;
    auto opened = dedup::NativeDirectoryWalker::beginAuthorizedRoot(
      reinterpret_cast<std::uintptr_t>(rootHandle.get()),
      extendedPath(root),
      std::move(handleLease),
      options);
    REQUIRE(opened.has_value());
    const auto failed = opened->advance(
      {},
      {},
      dedup::NativeDirectoryWalker::AuthorizedWalkQuantum{.maxEntries = 1U, .maxDirectories = 1U});
    REQUIRE(failed.status == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed);
    REQUIRE(failed.error.has_value());
    REQUIRE(failed.error->operation == dedup::NativeDirectoryWalkOperation::SpoolDirectory);
    REQUIRE(failed.error->errorCode.value() == ERROR_DISK_FULL);
    REQUIRE(leaseReleases.load(std::memory_order_relaxed) == 0);
  }
  REQUIRE(leaseReleases.load(std::memory_order_relaxed) == 1);

  std::atomic_int cancelledLeaseReleases = 0;
  {
    auto owner = std::shared_ptr<int>(new int(1), [&](int* value) {
      delete value;
      cancelledLeaseReleases.fetch_add(1, std::memory_order_relaxed);
    });
    auto handleLease = dedup::NativeDirectoryWalker::AuthorizedHandleLease::own(
      dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount, owner);
    owner.reset();
    auto opened = dedup::NativeDirectoryWalker::beginAuthorizedRoot(
      reinterpret_cast<std::uintptr_t>(rootHandle.get()),
      extendedPath(root),
      std::move(handleLease));
    REQUIRE(opened.has_value());
    std::atomic_bool cancel = false;
    const auto yielded = opened->advance(
      {},
      [&]() { return cancel.load(std::memory_order_acquire); },
      dedup::NativeDirectoryWalker::AuthorizedWalkQuantum{.maxEntries = 1U, .maxDirectories = 1U});
    REQUIRE(yielded.status == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Yielded);
    cancel.store(true, std::memory_order_release);
    const auto cancelled =
      opened->advance({}, [&]() { return cancel.load(std::memory_order_acquire); });
    REQUIRE(cancelled.status == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Cancelled);
    REQUIRE(cancelledLeaseReleases.load(std::memory_order_relaxed) == 0);
  }
  REQUIRE(cancelledLeaseReleases.load(std::memory_order_relaxed) == 1);
#else
  throw TestSkipped("Authorized resumable frontier bounds are Windows-only.");
#endif
}

}  // namespace

int main()
{
  int argc = 1;
  char applicationName[] = "fs_dedup_cleaner_native_directory_walker_tests";
  char* argv[] = {applicationName, nullptr};
  QCoreApplication application(argc, argv);

  const std::vector<std::pair<std::string_view, std::function<void()>>> tests{
    {"intrinsic protected root policy", intrinsicProtectedRootPolicyMatchesExactRootComponents},
    {"application directory junction aliases",
     applicationDirectoryAliasesRemainProtectedAndJunctionsAreNotFollowed},
    {"entry metadata and large fetch", entryMetadataAndLargeFetch},
    {"long paths", supportsLongPaths},
    {"cancellation", cancellationStopsBetweenEntries},
    {"work deque", workDequeUsesOwnerLifoAndThiefFifo},
    {"pending bound", pendingBoundUsesInlineFallback},
    {"reparse traversal", doesNotTraverseDirectoryReparsePoints},
    {"parallel traversal", parallelTraversalStaysBoundedAndUsesWorkers},
    {"descend filter", descendFilterPrunesSubtreeBeforeOpeningIt},
    {"authorized root replacement", authorizedHandleSurvivesRootReplacement},
    {"authorized parent replacement", authorizedHandlePinsOpenedParentBeforeCallbackReplacement},
    {"authorized reparse insertion", authorizedHandleRejectsInsertedReparseDirectory},
    {"authorized inaccessible child", authorizedInaccessibleChildSkipsOnlyThatSubtree},
    {"authorized deferred metadata failure", authorizedDeferredMetadataFailureSkipsOnlyThatSubtree},
    {"authorized case-sensitive siblings", authorizedHandlePreservesCaseSensitiveSiblings},
    {"authorized nested case-sensitive skip", authorizedNestedCaseSensitiveDirectoryIsSkippedForV5},
    {"authorized unsupported case query compatibility",
     authorizedUnsupportedCaseInfoFallsBackOnlyOnInsensitiveVolume},
    {"authorized legacy metadata compatibility",
     authorizedLegacyMetadataScansNonReparseCapableVolume},
    {"authorized legacy metadata fail closed", authorizedLegacyMetadataFallbackFailsClosed},
    {"authorized case transition", authorizedCaseSensitivityChangeDuringEnumerationFailsClosed},
    {"authorized handle bound and cancellation", authorizedTraversalBoundsOpenHandlesAndCancels},
    {"authorized disk frontier depth", authorizedTraversalUsesDiskFrontierBeyondHandleDepth},
    {"authorized disk frontier width",
     authorizedTraversalSpillsWideFrontierWithoutDroppingSubtrees},
    {"authorized frontier hot-cold ordering",
     authorizedTraversalPreservesLifoAcrossHotAndColdFrontier},
    {"authorized deferred-reopen cancellation", authorizedTraversalCancelsDuringDeferredReopen},
    {"authorized frontier byte admission", authorizedTraversalSpillsAtPendingByteAdmissionLimit},
    {"authorized frontier rollback",
     authorizedTraversalRollsBackEvictedHotRecordsAfterFinalMetadataFailure},
    {"authorized resumable quantum and exact lease",
     authorizedSessionYieldsFlatDirectoriesAndOwnsExactLease},
    {"authorized resumable frontier bound and cancellation",
     authorizedSessionBoundsColdFrontierAndReleasesAfterCancellation},
  };

  std::uint32_t passed = 0U;
  std::uint32_t skipped = 0U;
  std::uint32_t failed = 0U;
  for (const auto& [name, test] : tests)
  {
    try
    {
      test();
      ++passed;
      std::cout << "[PASS] " << name << '\n';
    }
    catch (const TestSkipped& error)
    {
      ++skipped;
      std::cout << "[SKIP] " << name << ": " << error.what() << '\n';
    }
    catch (const std::exception& error)
    {
      ++failed;
      std::cerr << "[FAIL] " << name << ": " << error.what() << '\n';
    }
  }

  std::cout << "NativeDirectoryWalkerTests: " << passed << " passed, " << failed << " failed, "
            << skipped << " skipped\n";
  return failed == 0U ? 0 : 1;
}
