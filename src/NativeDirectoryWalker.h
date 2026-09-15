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
  // Identity of the exact directory handle whose enumeration cursor produced
  // this entry. Authorized consumers use it to reject parent replacement
  // between enumeration and their relative no-follow reopen.
  NativeDirectoryIdentity parentIdentity;
  // Physical identity reported by the same directory enumeration snapshot as
  // the entry metadata. Authorized consumers can defer opening file content
  // until every traversal cursor has released its handle lease while still
  // detecting replacement between discovery and the later relative reopen.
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
  // Directories omitted by the intrinsic Windows safety policy.  They are
  // deliberately not reported as traversal issues because the omission is
  // expected and applies before any child handle is opened.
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
  // Optional caller policy evaluated before a directory entry is emitted or
  // opened.  The intrinsic Windows policy is always evaluated first by the
  // walker and cannot be disabled by this callback.
  using DirectoryAdmissionCallback = std::function<bool(const NativeDirectoryEntry&)>;

  // This is a hard bound for in-memory directory work. Generic traversal uses
  // inline fallback. Authorized traversal spills exact identity-bound work to
  // a delete-on-close disk frontier and reopens it no-follow from the retained
  // root, so path width/depth does not create an additional handle bound.
  std::size_t maxPendingDirectories = 4096;
  std::size_t maxPendingDirectoryBytes = std::size_t{8U} * 1024U * 1024U;
  // The identity-bound cold frontier is delete-on-close and share-denied, but
  // it is still explicitly size-bounded so an unusually wide tree cannot
  // consume unbounded private temporary storage.
  std::uint64_t maxFrontierSpoolBytes = 256ULL * 1024ULL * 1024ULL;
  // Windows traversal uses bounded cooperative workers. One preserves the
  // deterministic single-reader path for rotational and network storage.
  std::size_t workerCount = 1;
  // The current cache has case-folded text keys. Production scans must fail closed
  // before publishing a tree that can contain case-distinct sibling names.
  bool rejectCaseSensitiveDirectories = false;
  // Deterministic low-level seams for compatibility regressions. Production
  // callers leave these empty and use the native directory/volume queries.
  CaseSensitivityQuery caseSensitivityQueryOverride;
  CaseSensitivityQuery volumeCaseSensitiveLookupQueryOverride;
  // FileAttributeTagInfo, FileIdInfo, and FileIdExtdDirectoryInfo are not
  // implemented by some scan-capable filesystems (notably exFAT). A
  // GetFileInformationByHandle metadata fallback is permitted only after the
  // volume is proven unable to host reparse points. These seams make that compatibility path
  // deterministic in tests; production callers leave them empty.
  VolumeCapabilityQuery volumeReparsePointSupportQueryOverride;
  std::optional<int> extendedMetadataErrorOverrideForTesting;
  std::optional<int> extendedDirectoryErrorOverrideForTesting;
  ChildOpenErrorOverride childOpenErrorOverrideForTesting;
  ComponentValidityOverride componentValidityOverrideForTesting;
  DirectoryAdmissionCallback directoryAdmissionCallback;
  ReparseAccessPolicy reparseAccess{ReparseAccessPolicy::RejectAll};
  // A cloud worker enumerates one directory and leaves child opens to their
  // separate durable jobs. This mode never descends or probes child content.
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

// Owner operations use the back for depth-first work; thieves use the front.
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
  // Requests a cooperative, resumable boundary from an authorized session.
  // Unlike CancellationCallback this never makes the session terminal: the
  // current cursor remains owned by the session and the next advance resumes
  // at the first entry that has not yet been delivered.
  using YieldCallback = std::function<bool()>;
  using DescendCallback = std::function<bool(const NativeDirectoryEntry&)>;

  // Type-erased exclusive owner for the exact native-handle reservation held
  // by a resumable authorized traversal. In production the owner is an
  // OperationHandleBudget::Lease; keeping this generic leaves the native
  // walker independent of Qt and makes releasing the reservation inseparable
  // from destroying the session.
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
    // Both limits are required: a directory-count-only quantum still permits
    // one huge flat directory to monopolize a single-reader device.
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

  // Opens a resumable identity-bound traversal. The session exclusively owns
  // exactly AuthorizedTraversalHandleLeaseCount reservations until terminal
  // completion/cancellation/failure and destruction.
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

  // Windows production traversal. The borrowed root handle is duplicated at
  // entry and every child directory is opened no-follow relative to a held
  // parent handle before callbacks can race with a rename/replacement.
  [[nodiscard]] static NativeDirectoryWalkResult walkAuthorizedRoot(
    std::uintptr_t authorizedRootHandle,
    const std::filesystem::path& lexicalRoot,
    const EntryCallback& onEntry,
    const CancellationCallback& isCancelled = {},
    const NativeDirectoryWalkOptions& options = {},
    const DescendCallback& shouldDescend = {});
};

}  // namespace dedup
