#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace dedup {

using VolumeSerial = std::uint64_t;
using FileId128 = std::array<std::byte, 16>;
// Signed count of 100-nanosecond intervals since 1601-01-01 UTC on Windows.
using ChangeTime = std::int64_t;
using FileSize = std::uint64_t;
using LinkCount = std::uint64_t;
using FinalNormalizedPath = std::filesystem::path;
using FileAttributes = std::uint32_t;
using ReparseTag = std::uint32_t;

inline constexpr FileAttributes kFileAttributeReparsePoint = 0x00000400U;
inline constexpr ReparseTag kNoReparseTag = 0U;

enum class ReparseAccessPolicy : std::uint8_t
{
  RejectAll,
  AllowCloudReadTraversal,
};

// CFAPI defines CLOUD and CLOUD_1..CLOUD_F, and none of them is a name surrogate. Don't widen this
// to other Microsoft or non-surrogate tags.
[[nodiscard]] constexpr bool isCloudReparseTag(const ReparseTag tag) noexcept
{
  return (tag & 0xFFFF0FFFU) == 0x9000001AU;
}

[[nodiscard]] constexpr bool isCloudFileAttributes(const FileAttributes attributes) noexcept
{
  return (attributes & (0x00001000U | 0x00040000U | 0x00400000U)) != 0U;
}

[[nodiscard]] constexpr bool isCloudFile(
  const FileAttributes attributes, const ReparseTag tag = kNoReparseTag) noexcept
{
  return isCloudFileAttributes(attributes) || isCloudReparseTag(tag);
}

[[nodiscard]] constexpr bool rejectedReparsePoint(
  const FileAttributes attributes, const ReparseTag tag,
  const ReparseAccessPolicy policy = ReparseAccessPolicy::RejectAll) noexcept
{
  return (attributes & kFileAttributeReparsePoint) != 0U
         && !(policy == ReparseAccessPolicy::AllowCloudReadTraversal && isCloudReparseTag(tag));
}

[[nodiscard]] constexpr bool isReparsePoint(const FileAttributes attributes) noexcept
{
  return (attributes & kFileAttributeReparsePoint) != 0U;
}

enum class FileIdentityErrorCode : std::uint8_t
{
  UnsupportedPlatform,
  InvalidPath,
  UnsupportedPathSyntax,
  PathNotFound,
  NativeApiUnavailable,
  OpenFailed,
  MetadataQueryFailed,
  FinalPathQueryFailed,
  UnauthorizedReparsePoint,
  UnexpectedObjectType,
  PathChangedDuringInspection,
  SeekFailed,
  ReadFailed,
  RenameFailed,
  RemoveFailed,
  // The change on disk went through, but we couldn't prove that the requested destination path
  // names the changed object. Callers must keep their saved recovery context and must not report a
  // rollback.
  PathChangedAfterMutation,
};

enum class FileIdentityOperation : std::uint8_t
{
  None,
  NormalizePath,
  LoadNativeApi,
  OpenRoot,
  OpenComponent,
  QueryAttributesAndTag,
  QueryFileId,
  QueryBasicInfo,
  QueryStandardInfo,
  QueryFinalPath,
  OpenRelative,
  SeekContent,
  ReadContent,
  OpenForMutation,
  RenameByHandle,
  RemoveByHandle,
};

enum class NativeErrorDomain : std::uint8_t
{
  None,
  Win32,
  NtStatus,
};

struct FileIdentityError
{
  FileIdentityErrorCode code{FileIdentityErrorCode::InvalidPath};
  FileIdentityOperation operation{FileIdentityOperation::None};
  NativeErrorDomain nativeErrorDomain{NativeErrorDomain::None};
  std::uint32_t nativeError{};
  std::filesystem::path path;
  std::optional<ReparseTag> reparseTag;
};

// True only when a no-follow open of a child under an already open parent handle failed because the
// child is missing (ERROR_FILE_NOT_FOUND or ERROR_PATH_NOT_FOUND). A failed root open (an unmounted
// drive letter), a network or name-syntax error, or an NT-status fallback never proves that a
// directory was deleted or moved.
[[nodiscard]] constexpr bool isAuthoritativeMissingComponent(
  const FileIdentityErrorCode code,
  const FileIdentityOperation operation,
  const NativeErrorDomain nativeErrorDomain,
  const std::uint32_t nativeError) noexcept
{
  constexpr std::uint32_t kErrorFileNotFound = 2U;
  constexpr std::uint32_t kErrorPathNotFound = 3U;
  return code == FileIdentityErrorCode::PathNotFound
         && operation == FileIdentityOperation::OpenComponent
         && nativeErrorDomain == NativeErrorDomain::Win32
         && (nativeError == kErrorFileNotFound || nativeError == kErrorPathNotFound);
}

[[nodiscard]] constexpr bool isAuthoritativeMissingComponent(const FileIdentityError& error) noexcept
{
  return isAuthoritativeMissingComponent(
    error.code, error.operation, error.nativeErrorDomain, error.nativeError);
}

// Owns a Windows HANDLE without pulling Windows declarations into this header. The integer is
// pointer-sized and the constructor takes ownership. On other platforms the handle is always
// invalid and inspection returns UnsupportedPlatform.
class NativeFileHandle final
{
public:
  using native_handle_type = std::uintptr_t;

  constexpr NativeFileHandle() noexcept = default;
  explicit NativeFileHandle(native_handle_type ownedHandle) noexcept;
  ~NativeFileHandle();

  NativeFileHandle(const NativeFileHandle&) = delete;
  NativeFileHandle& operator=(const NativeFileHandle&) = delete;
  NativeFileHandle(NativeFileHandle&& other) noexcept;
  NativeFileHandle& operator=(NativeFileHandle&& other) noexcept;

  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] explicit operator bool() const noexcept;
  [[nodiscard]] constexpr native_handle_type get() const noexcept
  {
    return m_handle;
  }
  [[nodiscard]] native_handle_type release() noexcept;
  void reset(native_handle_type replacement = invalidNativeHandle()) noexcept;

  [[nodiscard]] static constexpr native_handle_type invalidNativeHandle() noexcept
  {
    return 0U;
  }

private:
  native_handle_type m_handle{invalidNativeHandle()};
};

struct PhysicalFileIdentity
{
  VolumeSerial volumeSerial{};
  FileId128 fileId{};
  ChangeTime changeTime{};
  FileSize sizeBytes{};
  LinkCount linkCount{};
  bool deletePending{};
  FinalNormalizedPath finalNormalizedPath;
  FileAttributes attributes{};
  // Zero when attributes does not contain kFileAttributeReparsePoint.
  ReparseTag reparseTag{kNoReparseTag};
  // Where the metadata came from, which also decides whether destructive recovery is allowed. Not
  // part of the identity key. Only inspected ExtendedFileId objects may be used for OpenFileById or
  // Recycle Bin operations.
  enum class Source : std::uint8_t
  {
    Unknown,
    ExtendedFileId,
    LegacyFileIndex,
  } source{Source::Unknown};
  // Zero when unknown. samePhysicalFile() and sameContentSnapshot() ignore it.
  std::int64_t lastWriteMs{};
};

// The default handle lets others write, rename and delete. Stronger modes block new opens for write
// or delete while the handle lives. The mutation variant also keeps DELETE access, so the handle
// that was hashed can then be renamed.
enum class FileContentLeaseMode : std::uint8_t
{
  SharedRead,
  NoDeleteSharing,
  NoWriteSharing,
  NoWriteOrDeleteSharing,
  NoWriteSharingForMutation,
  // Has DELETE access for handle-relative recovery but still lets the Windows shell open the file
  // for a Recycle Bin operation. The caller must hold a stronger lease until this handle's identity
  // is confirmed, and must check the content again after the shell is done.
  SharedReadForMutation,
};

struct LegacyFileInformation
{
  FileAttributes attributes{};
  VolumeSerial volumeSerial{};
  std::uint64_t fileId{};

  [[nodiscard]] bool operator==(const LegacyFileInformation&) const noexcept = default;
};

struct InspectedFile
{
  // Metadata-only, no-follow handle for the object represented by identity.
  NativeFileHandle handle;
  std::vector<NativeFileHandle> ancestorHandles;
  std::vector<PhysicalFileIdentity> ancestorIdentities;
  PhysicalFileIdentity identity;
  FileContentLeaseMode contentLeaseMode{FileContentLeaseMode::SharedRead};
  ReparseAccessPolicy reparseAccess{ReparseAccessPolicy::RejectAll};
};

struct FileInspectionPolicy
{
  using CaseSensitivityQuery = std::function<bool(std::uintptr_t, bool&, std::uint32_t&)>;
  using InformationClassErrorOverride =
    std::function<std::optional<std::uint32_t>(std::uintptr_t, FileIdentityOperation)>;
  using LegacyFileInformationQuery =
    std::function<bool(std::uintptr_t, LegacyFileInformation&, std::uint32_t&)>;

  // Reparse points along the path are refused unless cloud read traversal is selected. A final
  // component with one of these tags is inspected as the reparse point itself and never followed.
  std::span<const ReparseTag> allowedFinalReparseTags{};
  // Cloud traversal is opt-in and read-only. Mutation entry points never enable it.
  ReparseAccessPolicy reparseAccess{ReparseAccessPolicy::RejectAll};
  // For compatibility tests. Leave empty in production to use the native directory and volume
  // queries.
  CaseSensitivityQuery caseSensitivityQueryOverride;
  CaseSensitivityQuery volumeCaseSensitiveLookupQueryOverride;
  InformationClassErrorOverride informationClassErrorOverride;
  CaseSensitivityQuery volumeSupportsReparsePointsQueryOverride;
  LegacyFileInformationQuery legacyFileInformationQueryOverride;
};

using FileInspectionResult = std::expected<InspectedFile, FileIdentityError>;
using PhysicalIdentityResult = std::expected<PhysicalFileIdentity, FileIdentityError>;
using PhysicalFileReadResult = std::expected<std::size_t, FileIdentityError>;
using PhysicalFileSeekResult = std::expected<void, FileIdentityError>;
using PhysicalFileHandleResult = std::expected<NativeFileHandle, FileIdentityError>;
using PhysicalFileMutationResult = std::expected<void, FileIdentityError>;

enum class TrashCapability : std::uint8_t
{
  RecycleBin,
  ScanOnly,
};

enum class HandleRenamePolicy : std::uint8_t
{
  SameDirectoryOnly,
  SameVolumeRecovery,
};

struct HandleRenameTestingHooks final
{
  // Lets tests race the namespace at this point. Empty in production.
  std::function<void()> afterDestinationParentValidation;
  std::function<bool()> destinationProofMatches;
};

// Walks from the volume or share root and holds every parent handle. Each component is opened
// no-follow. Failures and unapproved reparse points are returned as errors.
[[nodiscard]] FileInspectionResult
  inspectPhysicalFile(
    const std::filesystem::path& path,
    FileInspectionPolicy policy = {},
    FileContentLeaseMode leaseMode = FileContentLeaseMode::SharedRead);

// Reopens a file on a local volume by its full 128-bit file ID. The open directory or file handle
// in the hint says which volume to use, so no privileged access to \\.\X: is needed. Recovery calls
// this only when both journaled paths are gone, then checks Recycle Bin ancestry and the journaled
// digest itself. The hint must have live ExtendedFileId capability. Legacy-only hints are refused.
[[nodiscard]] FileInspectionResult
  inspectPhysicalFileById(const InspectedFile& volumeHandleHint, const FileId128& fileId);

// Scope roots need directory-list access for handle-relative traversal. The root and all its
// ancestors share delete, so they can still be renamed or replaced. Revalidate the path right at
// each publication or mutation to catch that.
[[nodiscard]] FileInspectionResult inspectPhysicalDirectoryForTraversal(
  const std::filesystem::path& path, FileInspectionPolicy policy = {});

// Locks a directory path from the volume or share root down to the last component. Every component
// is opened no-follow with read-only sharing, so none can be renamed, turned into a reparse point
// or swapped while the lease is alive. Meant for private code that needs a path, such as SQLite,
// and can't take an open native handle.
[[nodiscard]] FileInspectionResult inspectPhysicalDirectoryForNamespaceLease(
  const std::filesystem::path& path,
  std::size_t maximumHandles = 64U,
  FileInspectionPolicy policy = {});

// Opens a regular file by relative path from an authorized directory handle the caller already
// holds. Every intermediate component is opened no-follow. SharedRead allows other writers and
// relies on comparing metadata before and after. A no-write lease blocks new write opens while the
// handle lives. The held ancestor handles share delete, so the caller must revalidate through
// ScopeAuthorization before publishing.
[[nodiscard]] FileInspectionResult inspectPhysicalChildForRead(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  FileInspectionPolicy policy = {},
  FileContentLeaseMode leaseMode = FileContentLeaseMode::SharedRead);

// Same check without FILE_READ_DATA. Cloud preparation uses it before asking for hydration, so
// reading metadata never reads file content.
[[nodiscard]] FileInspectionResult inspectPhysicalChildForMetadata(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  FileInspectionPolicy policy = {});

// Opens one file relative to an authorized directory proof the caller holds and rebuilds the full
// handle chain from the root. The proof must have been opened beneath authorizedRoot with
// inspectPhysicalDirectoryChildForTraversal(). This saves reopening the same parents for every
// sibling file. The path still has to be revalidated later through ScopeAuthorization.
[[nodiscard]] FileInspectionResult inspectPhysicalChildForReadFromDirectoryProof(
  const InspectedFile& authorizedRoot,
  const InspectedFile& authorizedDirectory,
  const std::filesystem::path& leafName,
  FileInspectionPolicy policy = {},
  FileContentLeaseMode leaseMode = FileContentLeaseMode::SharedRead);

// Opens a directory, no-follow, relative to an authorized root that is still held. The returned
// handle is metadata-only and can serve as a NativeDirectoryWalker root, but callers must compare
// its identity with the saved lease before use.
[[nodiscard]] FileInspectionResult inspectPhysicalDirectoryChildForTraversal(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  FileInspectionPolicy policy = {});

[[nodiscard]] FileInspectionResult inspectPhysicalChildForMutation(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  const PhysicalFileIdentity& expectedIdentity);

// Creates a new regular file under a directory lease the caller holds. Uses FILE_CREATE, doesn't
// follow reparse points, and blocks other write and delete opens. The handle is bound to the new
// file before any bytes are copied, and the held ancestor handles keep the destination path in
// place.
[[nodiscard]] FileInspectionResult createPhysicalChildForMutation(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  FileContentLeaseMode leaseMode = FileContentLeaseMode::NoWriteOrDeleteSharing);

// Sequential I/O on a handle from inspectPhysicalChildForRead. Never reopens the file by path.
[[nodiscard]] PhysicalFileSeekResult rewindPhysicalFileHandle(InspectedFile& openedFile);
[[nodiscard]] PhysicalFileReadResult
  readPhysicalFileHandle(InspectedFile& openedFile, std::span<std::byte> buffer);
[[nodiscard]] PhysicalFileHandleResult duplicatePhysicalFileHandle(const InspectedFile& openedFile);

// Opens an already authorized file so it can be changed within its directory. The path is inspected
// no-follow first, then the mutation handle must match the full expected identity snapshot. The
// returned handle has DELETE access and blocks other write and delete opens, so the caller can
// validate the file and then rename or remove that same object.
[[nodiscard]] FileInspectionResult openPhysicalFileForMutation(
  const std::filesystem::path& path,
  const PhysicalFileIdentity& expectedIdentity,
  FileContentLeaseMode leaseMode = FileContentLeaseMode::NoWriteSharingForMutation);

// Queries the held object again and checks that its final path still leads to the same identity and
// that it isn't delete-pending.
[[nodiscard]] PhysicalIdentityResult revalidatePhysicalFileHandle(
  const InspectedFile& openedFile, const std::function<void()>& peakHandleObserver = {});

[[nodiscard]] PhysicalIdentityResult queryPhysicalFileHandle(const InspectedFile& openedFile);

// Queries the held object again without comparing its size and times to the first inspection. Only
// for a newly created handle whose size and change time grow while bytes are copied. Callers must
// still compare the returned identity with the held handle's and check the content themselves.
[[nodiscard]] PhysicalIdentityResult refreshPhysicalFileHandle(
  const InspectedFile& openedFile);

// Renames an open file without resolving the source path again. Refuses to replace a destination or
// move to another directory. The returned handle still refers to the same file and has a fresh
// metadata snapshot.
[[nodiscard]] FileInspectionResult renamePhysicalFileByHandle(
  InspectedFile openedFile,
  const std::filesystem::path& destinationPath,
  HandleRenamePolicy policy = HandleRenamePolicy::SameDirectoryOnly,
  const HandleRenameTestingHooks* testingHooks = nullptr,
  const std::function<void()>& peakHandleObserver = {});

// Removes the authorized file through its own handle and ancestor chain, never by path. The caller
// must keep the identity context until this completes.
[[nodiscard]] PhysicalFileMutationResult removePhysicalFileByHandle(InspectedFile openedFile);

// On Windows a file's identity is the volume plus all 128 ID bits. Change time, link count,
// attributes, tag and path only describe a snapshot.
[[nodiscard]] constexpr bool
  samePhysicalFile(const PhysicalFileIdentity& left, const PhysicalFileIdentity& right) noexcept
{
  return left.volumeSerial == right.volumeSerial && left.fileId == right.fileId;
}

// Everything that has to match before a digest can be published: the snapshots before and after
// must be equal and neither may be delete-pending.
[[nodiscard]] constexpr bool
  sameContentSnapshot(const PhysicalFileIdentity& left, const PhysicalFileIdentity& right) noexcept
{
  return samePhysicalFile(left, right) && left.changeTime == right.changeTime
         && left.sizeBytes == right.sizeBytes && left.linkCount == right.linkCount
         && !left.deletePending && !right.deletePending && left.attributes == right.attributes
         && left.reparseTag == right.reparseTag;
}

// FAT and exFAT report no change time. There only the last write time, kept in 2 s steps, shows an
// edit that left the size alone.
[[nodiscard]] constexpr bool matchesStoredFileTimes(
  const PhysicalFileIdentity& current,
  const ChangeTime storedChangeTime,
  const std::int64_t storedModifiedMs) noexcept
{
  return current.changeTime == storedChangeTime
         && (storedChangeTime != 0 || storedModifiedMs == 0
             || current.lastWriteMs == storedModifiedMs);
}

// Checks that the anchor handle still names the same live object. A missing child counts as deleted
// only if this passes, because a removed volume or a delete-pending root looks the same.
[[nodiscard]] inline bool anchorHandleStillLive(const InspectedFile& anchor)
{
  const PhysicalIdentityResult current = queryPhysicalFileHandle(anchor);
  return current.has_value() && samePhysicalFile(*current, anchor.identity)
         && !current->deletePending;
}

// A rename through a handle keeps the same kernel file object, but FAT-family filesystems may give
// it a new legacy directory-entry index. Use this only across a change made through that already
// authorized handle. For anything opened by path use samePhysicalFile().
[[nodiscard]] constexpr bool sameObjectAfterHandleRename(
  const PhysicalFileIdentity& before, const PhysicalFileIdentity& after) noexcept
{
  if (
    before.source != after.source || before.sizeBytes != after.sizeBytes || before.deletePending
    || after.deletePending || isReparsePoint(before.attributes) || isReparsePoint(after.attributes))
  {
    return false;
  }
  if (before.source == PhysicalFileIdentity::Source::ExtendedFileId)
  {
    return samePhysicalFile(before, after) && before.linkCount == after.linkCount
           && before.reparseTag == after.reparseTag;
  }
  // Recycling through the shell on a FAT-family volume can change the directory-entry index and the
  // ordinary attributes. The open handle shows it is the same file, but callers must still rebind
  // to the destination and check the expected digest before reporting success.
  return before.source == PhysicalFileIdentity::Source::LegacyFileIndex
         && before.volumeSerial == after.volumeSerial;
}

}  // namespace dedup
