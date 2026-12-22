#pragma once

#include "FileIdentity.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <type_traits>
#include <utility>

namespace dedup {

inline constexpr std::uint32_t kNativeFileAttributeDirectory = 0x00000010U;
inline constexpr std::uint32_t kNativeFileAttributeReparsePoint = 0x00000400U;

struct NativeDirectoryTimestamp final
{
  std::int64_t secondsSinceUnixEpoch = 0;
  std::uint32_t nanoseconds = 0;

  [[nodiscard]] bool available() const noexcept
  {
    return secondsSinceUnixEpoch != 0 || nanoseconds != 0;
  }

  bool operator==(const NativeDirectoryTimestamp&) const = default;
};

struct NativeDirectoryIdentity final
{
  std::uint64_t volumeSerial = 0;
  std::array<std::byte, 16> fileId{};
  bool available = false;

  bool operator==(const NativeDirectoryIdentity&) const = default;
};

struct NativeDirectoryEntry final
{
  // Windows paths are absolute extended-length paths (\\?\ or \\?\UNC\).
  std::filesystem::path path;
  std::filesystem::path name;
  // Lexical path relative to the authorized root. Empty for the root itself
  // and for the path-based walk() entry point.
  std::filesystem::path relativePath;
  std::uint32_t attributes = 0;
  std::uint64_t size = 0;
  NativeDirectoryTimestamp creationTimeUtc;
  NativeDirectoryTimestamp lastAccessTimeUtc;
  NativeDirectoryTimestamp lastWriteTimeUtc;
  // Identity of the directory handle that produced this entry. Lets authorized callers notice that
  // the parent was replaced between enumeration and their relative no-follow reopen.
  NativeDirectoryIdentity parentIdentity;
  // Physical identity from the same enumeration snapshot as the metadata. Authorized callers can
  // wait to open the file until every traversal cursor has released its handles and still notice if
  // it was replaced in between.
  NativeDirectoryIdentity identity;
  std::uint32_t reparseTag = 0;

  [[nodiscard]] bool isDirectory() const noexcept
  {
    return (attributes & kNativeFileAttributeDirectory) != 0U;
  }

  [[nodiscard]] bool isReparsePoint() const noexcept
  {
    return (attributes & kNativeFileAttributeReparsePoint) != 0U;
  }
};

enum class NativeDirectoryWalkStatus : std::uint8_t
{
  Completed,
  Cancelled,
  Failed,
};

enum class NativeDirectoryWalkOperation : std::uint8_t
{
  NormalizeRoot,
  InspectRoot,
  OpenDirectory,
  SpoolDirectory,
  ReadDirectory,
  ReadMetadata,
};

struct NativeDirectoryWalkError final
{
  NativeDirectoryWalkOperation operation = NativeDirectoryWalkOperation::OpenDirectory;
  std::filesystem::path path;
  std::error_code errorCode;
};

struct NativeDirectoryWalkStatistics final
{
  std::uint64_t entriesVisited = 0;
  std::uint64_t directoriesOpened = 0;
  std::uint64_t reparseDirectoriesSkipped = 0;
  std::uint64_t inaccessibleDirectoriesSkipped = 0;
  std::uint64_t vanishedDirectoriesSkipped = 0;
  std::uint64_t identityChangedDirectoriesSkipped = 0;
  // Directories skipped by the built-in Windows safety policy. Not reported as issues, because the
  // skip is expected and happens before any child handle is opened.
  std::uint64_t intrinsicDirectoriesSkipped = 0;
  std::uint64_t invalidNameEntriesSkipped = 0;
  std::uint64_t caseSensitiveDirectoriesObserved = 0;
  std::uint64_t caseSensitiveDirectoriesSkipped = 0;
  std::uint64_t inlineDirectoryFallbacks = 0;
  std::uint64_t spilledDirectories = 0;
  std::size_t peakSpilledDirectories = 0;
  std::uint64_t frontierSpoolPeakBytes = 0;
  std::size_t peakPendingDirectories = 0;
  std::uint64_t peakPendingDirectoryBytes = 0;
  bool largeFetchAttempted = false;
  bool largeFetchUsed = false;
  bool largeFetchFallbackUsed = false;
};

struct NativeDirectoryWalkOptions final
{
  using CaseSensitivityQuery = std::function<bool(std::uintptr_t, bool&, std::error_code&)>;
  using VolumeCapabilityQuery = std::function<bool(std::uintptr_t, bool&, std::error_code&)>;
  using ChildOpenErrorOverride =
    std::function<std::optional<std::error_code>(std::uintptr_t, const std::filesystem::path&)>;
  using ComponentValidityOverride =
    std::function<std::optional<bool>(const std::filesystem::path&)>;
  // Optional caller check that runs before a directory entry is emitted or opened. The built-in
  // Windows policy always runs first and this callback can't turn it off.
  using DirectoryAdmissionCallback = std::function<bool(const NativeDirectoryEntry&)>;

  // Hard limit on directories queued in memory. Past it, generic traversal continues inline.
  // Authorized traversal spills identity-bound work to a delete-on-close file and reopens it
  // no-follow from the root handle, so wide or deep trees don't need more handles.
  std::size_t maxPendingDirectories = 4096;
  std::size_t maxPendingDirectoryBytes = std::size_t{8U} * 1024U * 1024U;
  // The spill file is delete-on-close and not shared, but it still needs a size limit so a very
  // wide tree can't fill up temporary storage.
  std::uint64_t maxFrontierSpoolBytes = 256ULL * 1024ULL * 1024ULL;
  // Number of cooperative workers for Windows traversal. One keeps the deterministic single-reader
  // path for rotational and network storage.
  std::size_t workerCount = 1;
  // Text keys in the current cache are case-folded. Production scans must refuse a tree that can
  // hold names differing only in case before publishing it.
  bool rejectCaseSensitiveDirectories = false;
  // Overrides for compatibility tests. Empty in production, which uses the native directory and
  // volume queries.
  CaseSensitivityQuery caseSensitivityQueryOverride;
  CaseSensitivityQuery volumeCaseSensitiveLookupQueryOverride;
  // Some filesystems we can scan, notably exFAT, don't implement FileAttributeTagInfo, FileIdInfo
  // and FileIdExtdDirectoryInfo. Falling back to GetFileInformationByHandle is allowed only after
  // the volume is proven unable to host reparse points. Tests set these to force that path.
  // Production leaves them empty.
  VolumeCapabilityQuery volumeReparsePointSupportQueryOverride;
  std::optional<int> extendedMetadataErrorOverrideForTesting;
  std::optional<int> extendedDirectoryErrorOverrideForTesting;
  ChildOpenErrorOverride childOpenErrorOverrideForTesting;
  ComponentValidityOverride componentValidityOverrideForTesting;
  DirectoryAdmissionCallback directoryAdmissionCallback;
  ReparseAccessPolicy reparseAccess{ReparseAccessPolicy::RejectAll};
  // For cloud workers, which list one directory and leave opening the children to separate saved
  // jobs. Never descends or probes child content.
  bool metadataOnlyChildren = false;
};

struct NativeDirectoryWalkResult final
{
  NativeDirectoryWalkStatus status = NativeDirectoryWalkStatus::Completed;
  NativeDirectoryWalkStatistics statistics;
  std::optional<NativeDirectoryWalkError> error;

  [[nodiscard]] bool completed() const noexcept
  {
    return status == NativeDirectoryWalkStatus::Completed;
  }
};

// The owner works at the back, depth first. Thieves take from the front.
class NativeDirectoryWorkDeque final
{
public:
  explicit NativeDirectoryWorkDeque(std::size_t maxPendingDirectories);

  NativeDirectoryWorkDeque(const NativeDirectoryWorkDeque&) = delete;
  NativeDirectoryWorkDeque& operator=(const NativeDirectoryWorkDeque&) = delete;

  [[nodiscard]] bool tryPushLocal(std::filesystem::path directory);
  [[nodiscard]] std::optional<std::filesystem::path> popLocal();
  [[nodiscard]] std::optional<std::filesystem::path> trySteal();
  [[nodiscard]] std::size_t size() const;
  [[nodiscard]] bool empty() const;
  [[nodiscard]] std::size_t maxPendingDirectories() const noexcept;

private:
  const std::size_t m_maxPendingDirectories;
  mutable std::mutex m_mutex;
  std::deque<std::filesystem::path> m_directories;
};

class NativeDirectoryWalker final
{
public:
  using EntryCallback = std::function<void(const NativeDirectoryEntry&)>;
  using CancellationCallback = std::function<bool()>;
  // Asks an authorized session to stop at a point it can resume from. Unlike CancellationCallback
  // this never ends the session. The session keeps its cursor, and the next advance starts at the
  // first entry not yet delivered.
  using YieldCallback = std::function<bool()>;
  using DescendCallback = std::function<bool(const NativeDirectoryEntry&)>;

  // Type-erased, exclusive owner of the handle reservation behind a resumable authorized traversal.
  // In production it holds an OperationHandleBudget::Lease. Type erasure keeps the walker free of
  // Qt, and destroying the session always releases the reservation.
  class AuthorizedHandleLease final
  {
  public:
    AuthorizedHandleLease() = default;
    AuthorizedHandleLease(const AuthorizedHandleLease&) = delete;
    AuthorizedHandleLease& operator=(const AuthorizedHandleLease&) = delete;
    AuthorizedHandleLease(AuthorizedHandleLease&&) noexcept = default;
    AuthorizedHandleLease& operator=(AuthorizedHandleLease&&) noexcept = default;

    template<typename Owner>
      requires(!std::is_same_v<std::remove_cvref_t<Owner>, AuthorizedHandleLease>)
    [[nodiscard]] static AuthorizedHandleLease own(const std::size_t handles, Owner&& owner)
    {
      AuthorizedHandleLease lease;
      lease.m_handles = handles;
      lease.m_owner = [owned = std::forward<Owner>(owner)]() mutable { static_cast<void>(owned); };
      return lease;
    }

    [[nodiscard]] bool valid() const noexcept
    {
      return m_handles != 0U && static_cast<bool>(m_owner);
    }
    [[nodiscard]] std::size_t count() const noexcept
    {
      return m_handles;
    }

  private:
    std::size_t m_handles = 0U;
    std::move_only_function<void()> m_owner;
  };

  static constexpr std::size_t AuthorizedTraversalHandleLeaseCount = 6U;

  struct AuthorizedWalkQuantum final
  {
    // Both limits are needed. With only a directory count, one huge flat directory could keep a
    // single-reader device to itself.
    std::size_t maxEntries = 512U;
    std::size_t maxDirectories = 8U;
  };

  enum class AuthorizedAdvanceStatus : std::uint8_t
  {
    Yielded,
    Completed,
    Cancelled,
    Failed,
  };

  struct AuthorizedAdvanceResult final
  {
    AuthorizedAdvanceStatus status = AuthorizedAdvanceStatus::Failed;
    NativeDirectoryWalkStatistics statistics;
    std::optional<NativeDirectoryWalkError> error;
    std::size_t quantumEntries = 0U;
    std::size_t quantumDirectories = 0U;

    [[nodiscard]] bool terminal() const noexcept
    {
      return status != AuthorizedAdvanceStatus::Yielded;
    }
  };

  class AuthorizedSession final
  {
  public:
    ~AuthorizedSession();
    AuthorizedSession(const AuthorizedSession&) = delete;
    AuthorizedSession& operator=(const AuthorizedSession&) = delete;
    AuthorizedSession(AuthorizedSession&&) noexcept;
    AuthorizedSession& operator=(AuthorizedSession&&) noexcept;

    [[nodiscard]] AuthorizedAdvanceResult
      advance(const EntryCallback& onEntry, const CancellationCallback& isCancelled = {});
    [[nodiscard]] AuthorizedAdvanceResult advance(
      const EntryCallback& onEntry,
      const CancellationCallback& isCancelled,
      const AuthorizedWalkQuantum& quantum,
      const DescendCallback& shouldDescend = {},
      const YieldCallback& shouldYield = {});

  private:
    friend class NativeDirectoryWalker;
    struct Impl;
    explicit AuthorizedSession(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> m_impl;
  };

  using AuthorizedSessionResult = std::expected<AuthorizedSession, NativeDirectoryWalkError>;

  // Starts a resumable traversal bound to the root's identity. The session alone owns
  // AuthorizedTraversalHandleLeaseCount reservations until it completes, fails or is cancelled, and
  // is then destroyed.
  [[nodiscard]] static AuthorizedSessionResult beginAuthorizedRoot(
    std::uintptr_t authorizedRootHandle,
    const std::filesystem::path& lexicalRoot,
    AuthorizedHandleLease handleLease,
    const NativeDirectoryWalkOptions& options = {});

  [[nodiscard]] static NativeDirectoryWalkResult walk(
    const std::filesystem::path& root,
    const EntryCallback& onEntry,
    const CancellationCallback& isCancelled = {},
    const NativeDirectoryWalkOptions& options = {},
    const DescendCallback& shouldDescend = {});

  // Windows traversal for production. The borrowed root handle is duplicated on entry, and every
  // child directory is opened no-follow relative to a held parent handle before callbacks can race
  // with a rename or replacement.
  [[nodiscard]] static NativeDirectoryWalkResult walkAuthorizedRoot(
    std::uintptr_t authorizedRootHandle,
    const std::filesystem::path& lexicalRoot,
    const EntryCallback& onEntry,
    const CancellationCallback& isCancelled = {},
    const NativeDirectoryWalkOptions& options = {},
    const DescendCallback& shouldDescend = {});
};

}  // namespace dedup
