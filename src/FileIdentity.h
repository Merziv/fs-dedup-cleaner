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

// CFAPI defines CLOUD and CLOUD_1..CLOUD_F. None is a name surrogate.
// Do not generalize this to arbitrary Microsoft/non-name-surrogate tags.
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
  // The namespace mutation completed, but the requested absolute destination
  // could not be proven to name the mutated object. Callers must retain
  // durable recovery context instead of reporting rollback.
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

// True only for a no-follow component open beneath an already-open parent
// handle that failed because the named child is absent (ERROR_FILE_NOT_FOUND or
// ERROR_PATH_NOT_FOUND).  Root opens (an unmounted drive letter), network and
// name-syntax failures, and NT-status fallbacks are never evidence that a
// directory was deleted or moved away.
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

// Owns a Windows HANDLE without exposing Windows declarations in this header.
// The integer is pointer-sized and adopts ownership. On non-Windows platforms,
// construction produces an invalid handle and inspection returns UnsupportedPlatform.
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
  // Live metadata provenance and destructive-recovery capability. This is not
  // part of the physical identity key; only inspected ExtendedFileId objects
  // may gate OpenFileById or Recycle Bin operations.
  enum class Source : std::uint8_t
  {
    Unknown,
    ExtendedFileId,
    LegacyFileIndex,
  } source{Source::Unknown};
};

// The default inspection handle permits unrelated writers and namespace
// mutation. Stronger modes selectively deny new write or delete-sharing opens
// for the lifetime of the handle. The mutation variant additionally retains
// DELETE access so that the same handle can be renamed after its bytes have
// been hashed.
enum class FileContentLeaseMode : std::uint8_t
{
  SharedRead,
  NoDeleteSharing,
  NoWriteSharing,
  NoWriteOrDeleteSharing,
  NoWriteSharingForMutation,
  // Retains DELETE access for handle-relative recovery while permitting the
  // Windows shell to open the same object for a Recycle Bin operation.  The
  // caller must keep an overlapping stronger lease until this handle is
  // identity-bound and must revalidate content after the shell mutation.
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

struct ReparsePointInfo
{
  FinalNormalizedPath finalNormalizedPath;
  FileAttributes attributes{};
  ReparseTag tag{kNoReparseTag};
};

struct FileInspectionPolicy
{
  using CaseSensitivityQuery = std::function<bool(std::uintptr_t, bool&, std::uint32_t&)>;
  using InformationClassErrorOverride =
    std::function<std::optional<std::uint32_t>(std::uintptr_t, FileIdentityOperation)>;
  using LegacyFileInformationQuery =
    std::function<bool(std::uintptr_t, LegacyFileInformation&, std::uint32_t&)>;

  // Unless cloud read traversal is explicitly selected, intermediate reparse
  // points are denied. A matching final tag is inspected as the reparse-point
  // object itself and is never followed.
  std::span<const ReparseTag> allowedFinalReparseTags{};
  // Read-only cloud traversal is explicit. Mutation entrypoints never opt in.
  ReparseAccessPolicy reparseAccess{ReparseAccessPolicy::RejectAll};
  // Deterministic low-level seams for compatibility tests. Production callers
  // leave these empty and use native directory/volume metadata queries.
  CaseSensitivityQuery caseSensitivityQueryOverride;
  CaseSensitivityQuery volumeCaseSensitiveLookupQueryOverride;
  InformationClassErrorOverride informationClassErrorOverride;
  CaseSensitivityQuery volumeSupportsReparsePointsQueryOverride;
  LegacyFileInformationQuery legacyFileInformationQueryOverride;
};

using FileInspectionResult = std::expected<InspectedFile, FileIdentityError>;
using ReparsePointResult = std::expected<std::optional<ReparsePointInfo>, FileIdentityError>;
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
  // Deterministic namespace-race seam. Production callers leave this empty.
  std::function<void()> afterDestinationParentValidation;
  std::function<bool()> destinationProofMatches;
};

// Walks from a volume/share root using held parent handles. Every component is
// opened no-follow; failures and unapproved reparse points are explicit errors.
[[nodiscard]] FileInspectionResult
  inspectPhysicalFile(
    const std::filesystem::path& path,
    FileInspectionPolicy policy = {},
    FileContentLeaseMode leaseMode = FileContentLeaseMode::SharedRead);

// Reopens a local-volume file by its complete 128-bit physical identifier.
// The already-open directory/file hint supplies the target volume without
// requiring privileged direct access to a \\.\X: volume device. Recovery uses
// this only after both journaled locators disappeared, then independently
// verifies Recycle Bin ancestry and the journaled digest. The hint must carry
// live ExtendedFileId capability; legacy-only volume hints fail closed.
[[nodiscard]] FileInspectionResult
  inspectPhysicalFileById(const InspectedFile& volumeHandleHint, const FileId128& fileId);

// Scope roots need directory-list access retained for handle-relative traversal.
// The root and every absolute ancestor permit delete sharing: rename/replacement
// remains possible and must be detected by fresh locator-bound revalidation at
// each publication or mutation linearization point.
[[nodiscard]] FileInspectionResult inspectPhysicalDirectoryForTraversal(
  const std::filesystem::path& path, FileInspectionPolicy policy = {});

// Locks an absolute directory namespace from its volume/share root through the
// final component. Every component is opened no-follow with read-only sharing,
// so none can be renamed, retagged as a reparse point, or substituted while the
// returned lease is alive. The bounded handle chain is intended for private path-based consumers
// (such as SQLite) that cannot adopt an already-open native file handle.
[[nodiscard]] FileInspectionResult inspectPhysicalDirectoryForNamespaceLease(
  const std::filesystem::path& path,
  std::size_t maximumHandles = 64U,
  FileInspectionPolicy policy = {});

// Opens a regular file by walking a lexical relative path from an already-held,
// authorized directory handle. Every intermediate component is opened no-follow.
// SharedRead permits unrelated writers and relies on before/after metadata
// validation; a no-write lease denies new write opens for the handle lifetime.
// Its retained ancestor-directory handles permit delete sharing; the caller
// must use the ScopeAuthorization revalidation contract before publication.
[[nodiscard]] FileInspectionResult inspectPhysicalChildForRead(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  FileInspectionPolicy policy = {},
  FileContentLeaseMode leaseMode = FileContentLeaseMode::SharedRead);

// Same anchored proof without FILE_READ_DATA. Cloud preparation uses this
// before requesting hydration so metadata discovery never reads file content.
[[nodiscard]] FileInspectionResult inspectPhysicalChildForMetadata(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  FileInspectionPolicy policy = {});

// Opens one leaf relative to a previously authorized, retained directory proof
// while rebuilding the complete root-to-leaf handle chain.  The directory proof
// must have been opened beneath authorizedRoot with
// inspectPhysicalDirectoryChildForTraversal().  This avoids reopening every
// unchanged parent component for sibling files without weakening the later
// locator-bound ScopeAuthorization revalidation.
[[nodiscard]] FileInspectionResult inspectPhysicalChildForReadFromDirectoryProof(
  const InspectedFile& authorizedRoot,
  const InspectedFile& authorizedDirectory,
  const std::filesystem::path& leafName,
  FileInspectionPolicy policy = {},
  FileContentLeaseMode leaseMode = FileContentLeaseMode::SharedRead);

// Opens a no-follow directory relative to a retained authorized root. The
// returned metadata-only handle is suitable as a NativeDirectoryWalker root;
// callers must still compare identity with the durable lease before use.
[[nodiscard]] FileInspectionResult inspectPhysicalDirectoryChildForTraversal(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  FileInspectionPolicy policy = {});

[[nodiscard]] FileInspectionResult inspectPhysicalChildForMutation(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  const PhysicalFileIdentity& expectedIdentity);

// Creates a new regular file relative to an already-held directory lease.  The
// final component is opened with FILE_CREATE semantics, no reparse following,
// and a no-write/no-delete sharing lease.  The returned handle therefore binds
// the new leaf before any bytes are copied into it and keeps the destination
// namespace anchored through the retained ancestor handles.
[[nodiscard]] FileInspectionResult createPhysicalChildForMutation(
  const InspectedFile& authorizedRoot,
  const std::filesystem::path& relativePath,
  FileContentLeaseMode leaseMode = FileContentLeaseMode::NoWriteOrDeleteSharing);

// Sequential content I/O for a handle returned by inspectPhysicalChildForRead.
// These functions never reopen path text.
[[nodiscard]] PhysicalFileSeekResult rewindPhysicalFileHandle(InspectedFile& openedFile);
[[nodiscard]] PhysicalFileReadResult
  readPhysicalFileHandle(InspectedFile& openedFile, std::span<std::byte> buffer);
[[nodiscard]] PhysicalFileHandleResult duplicatePhysicalFileHandle(const InspectedFile& openedFile);

// Opens the already-authorized object for same-directory mutation. The path is
// inspected no-follow first, then a mutation handle is checked against the
// complete expected identity snapshot before it is returned. The retained
// handle has DELETE access while denying other write and delete opens, so the
// exact object remains suitable for validate-then-rename or removal.
[[nodiscard]] FileInspectionResult openPhysicalFileForMutation(
  const std::filesystem::path& path,
  const PhysicalFileIdentity& expectedIdentity,
  FileContentLeaseMode leaseMode = FileContentLeaseMode::NoWriteSharingForMutation);

// Requeries the held object and verifies that the same identity is still
// reachable at its final locator and is not delete-pending.
[[nodiscard]] PhysicalIdentityResult revalidatePhysicalFileHandle(
  const InspectedFile& openedFile, const std::function<void()>& peakHandleObserver = {});

[[nodiscard]] PhysicalIdentityResult queryPhysicalFileHandle(const InspectedFile& openedFile);

// Requeries the held object without comparing mutable content metadata to the
// original inspection snapshot.  This is only for a newly-created handle whose
// size and change time are expected to advance while bytes are copied; callers
// must still compare the returned physical identity with the retained handle
// identity and perform their own content-bound checks.
[[nodiscard]] PhysicalIdentityResult refreshPhysicalFileHandle(
  const InspectedFile& openedFile);

// Renames an opened object without resolving the source path again. Destination
// replacement and cross-directory moves are rejected. The returned handle keeps
// referring to the same physical object and carries a refreshed metadata snapshot.
[[nodiscard]] FileInspectionResult renamePhysicalFileByHandle(
  InspectedFile openedFile,
  const std::filesystem::path& destinationPath,
  HandleRenamePolicy policy = HandleRenamePolicy::SameDirectoryOnly,
  const HandleRenameTestingHooks* testingHooks = nullptr,
  const std::function<void()>& peakHandleObserver = {});

// Removes only the already-authorized file object through its retained handle
// and ancestor chain. The caller must retain the returned identity context
// until this operation completes; path text is never reopened for deletion.
[[nodiscard]] PhysicalFileMutationResult removePhysicalFileByHandle(InspectedFile openedFile);

// Detects the generic reparse attribute, so unknown and future tags are not
// missed. A reparse point below another reparse point is denied at the ancestor.
[[nodiscard]] ReparsePointResult detectReparsePoint(const std::filesystem::path& path);

// Change time, link count, attributes, tag, and path describe a snapshot but do
// not participate in physical identity. Windows identity is volume + all 128 ID bits.
[[nodiscard]] constexpr bool
  samePhysicalFile(const PhysicalFileIdentity& left, const PhysicalFileIdentity& right) noexcept
{
  return left.volumeSerial == right.volumeSerial && left.fileId == right.fileId;
}

// Complete content-publication snapshot. A digest is publishable only when the
// before/after snapshots compare equal and neither side is delete-pending.
[[nodiscard]] constexpr bool
  sameContentSnapshot(const PhysicalFileIdentity& left, const PhysicalFileIdentity& right) noexcept
{
  return samePhysicalFile(left, right) && left.changeTime == right.changeTime
         && left.sizeBytes == right.sizeBytes && left.linkCount == right.linkCount
         && !left.deletePending && !right.deletePending && left.attributes == right.attributes
         && left.reparseTag == right.reparseTag;
}

// Confirms that a retained anchor handle still names the same live object.  A
// child miss is authoritative only while its anchor passes this check: a
// removed volume or a delete-pending root must not be read as a deleted child.
[[nodiscard]] inline bool anchorHandleStillLive(const InspectedFile& anchor)
{
  const PhysicalIdentityResult current = queryPhysicalFileHandle(anchor);
  return current.has_value() && samePhysicalFile(*current, anchor.identity)
         && !current->deletePending;
}

// A handle-relative rename keeps referring to the same kernel file object, but
// FAT-family filesystems can assign a new legacy directory-entry index. This
// predicate is only valid across a mutation performed through that already
// authorized handle; unrelated path opens must continue using
// samePhysicalFile().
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
  // Shell recycling on FAT-family volumes can refresh the directory-entry
  // index and ordinary file attributes. The still-held kernel handle supplies
  // continuity; callers must additionally rebound the destination and verify
  // the expected digest before publishing success.
  return before.source == PhysicalFileIdentity::Source::LegacyFileIndex
         && before.volumeSerial == after.volumeSerial;
}

}  // namespace dedup
