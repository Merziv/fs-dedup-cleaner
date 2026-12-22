#pragma once

#include "FileIdentity.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace dedup {

struct VolumeFileId
{
  VolumeSerial volumeSerial{};
  FileId128 fileId{};

  friend constexpr bool operator==(const VolumeFileId&, const VolumeFileId&) noexcept = default;
};

struct VolumeFileIdHash
{
  [[nodiscard]] std::size_t operator()(const VolumeFileId& value) const noexcept;
};

enum class UsnChangeKind : std::uint8_t
{
  None = 0,
  Create = 1U << 0U,
  Delete = 1U << 1U,
  RenameFrom = 1U << 2U,
  RenameTo = 1U << 3U,
  DataChange = 1U << 4U,
  HardLinkChange = 1U << 5U,
  ReparsePointChange = 1U << 6U,
};

[[nodiscard]] constexpr UsnChangeKind
  operator|(const UsnChangeKind left, const UsnChangeKind right) noexcept
{
  return static_cast<UsnChangeKind>(
    static_cast<std::uint32_t>(left) | static_cast<std::uint32_t>(right));
}

constexpr UsnChangeKind& operator|=(UsnChangeKind& left, const UsnChangeKind right) noexcept
{
  left = left | right;
  return left;
}

[[nodiscard]] constexpr bool
  hasUsnChangeKind(const UsnChangeKind value, const UsnChangeKind kind) noexcept
{
  return (static_cast<std::uint32_t>(value) & static_cast<std::uint32_t>(kind)) != 0U;
}

struct UsnChangeRecord
{
  VolumeFileId key;
  VolumeFileId parentKey;
  std::int64_t usn{};
  std::int64_t timestamp100ns{};
  std::uint32_t nativeReasons{};
  UsnChangeKind kinds{UsnChangeKind::None};
  FileAttributes fileAttributes{};
  std::uint16_t recordMajorVersion{};
  std::uint16_t recordMinorVersion{};
  std::u16string fileName;
};

enum class UsnJournalErrorCode : std::uint8_t
{
  UnsupportedPlatform,
  InvalidArgument,
  InvalidPath,
  UncPath,
  NonNtfsVolume,
  VolumeUnavailable,
  AccessDenied,
  JournalUnavailable,
  JournalReplaced,
  JournalWrapped,
  CheckpointAhead,
  UnsupportedRecordVersion,
  MalformedJournalData,
  NativeReadFailed,
  IdentityUnavailable,
  Cancelled,
};

struct UsnJournalError
{
  UsnJournalErrorCode code{UsnJournalErrorCode::InvalidArgument};
  std::uint32_t nativeError{};

  [[nodiscard]] constexpr bool requiresFullTraversal() const noexcept
  {
    return code != UsnJournalErrorCode::InvalidArgument && code != UsnJournalErrorCode::Cancelled;
  }
};

template<typename T>
using UsnJournalResult = std::expected<T, UsnJournalError>;

struct UsnCheckpoint
{
  std::uint64_t journalId{};
  std::int64_t nextUsn{};
};

struct UsnJournalState
{
  VolumeSerial volumeSerial{};
  std::uint64_t journalId{};
  std::int64_t firstUsn{};
  std::int64_t nextUsn{};
  std::int64_t lowestValidUsn{};
  std::uint16_t minSupportedMajorVersion{};
  std::uint16_t maxSupportedMajorVersion{};

  [[nodiscard]] constexpr UsnCheckpoint checkpoint() const noexcept
  {
    return UsnCheckpoint{journalId, nextUsn};
  }
};

struct UsnParsedBuffer
{
  std::int64_t returnedNextUsn{};
  std::int64_t resumeUsn{};
  std::size_t recordsConsumed{};
  bool complete{};
  std::vector<UsnChangeRecord> changes;
};

struct UsnReadOptions
{
  static constexpr std::size_t kMinimumBufferBytes = std::size_t{4U} * 1024U;
  static constexpr std::size_t kDefaultBufferBytes = std::size_t{64U} * 1024U;
  static constexpr std::size_t kMaximumBufferBytes = std::size_t{1024U} * 1024U;
  static constexpr std::size_t kMaximumRecords = std::size_t{1024U} * 1024U;
  static constexpr std::size_t kMaximumBatches = 4096U;
  static constexpr std::uint64_t kMaximumBytes = 256ULL * 1024ULL * 1024ULL;

  std::size_t bufferBytes{kDefaultBufferBytes};
  std::size_t maxRecords{std::size_t{64U} * 1024U};
  std::size_t maxBatches{64U};
  std::uint64_t maxBytes{8ULL * 1024ULL * 1024ULL};
  // When positive, stop at this earlier captured fence, so changes made after reconciliation began
  // stay out of the page. Must lie between the given checkpoint and the journal's current NextUsn.
  std::int64_t targetNextUsn{};
  const std::atomic_bool* cancellationToken{};
};

struct UsnReadPage
{
  UsnJournalState journal;
  UsnCheckpoint checkpoint;
  std::vector<UsnChangeRecord> changes;
  std::size_t recordsRead{};
  std::size_t batchesRead{};
  std::uint64_t bytesRead{};
  bool complete{};
};

class UsnJournal final
{
public:
  UsnJournal() = delete;

  // Looks at an existing journal. Never creates, deletes or modifies one and never enables
  // privileges. On a capability failure the caller has to do a normal full traversal.
  [[nodiscard]] static UsnJournalResult<UsnJournalState>
    query(const std::filesystem::path& path, const std::atomic_bool* cancellationToken = nullptr);

  // Resolves a live NTFS file or directory ID without trusting a path that may have changed.
  // Deleted IDs are expected to fail. Callers can resolve parentKey and append the journal's file
  // name.
  [[nodiscard]] static UsnJournalResult<std::filesystem::path> resolvePathByFileId(
    const std::filesystem::path& pathOnVolume,
    const VolumeFileId& identity,
    const std::atomic_bool* cancellationToken = nullptr);

  // Reads one page, up to the NextUsn captured by the first query. If complete is false, save
  // checkpoint and call again to continue the same journal. That is not a fallback.
  [[nodiscard]] static UsnJournalResult<UsnReadPage> readSince(
    const std::filesystem::path& path,
    const UsnCheckpoint& checkpoint,
    const UsnReadOptions& options = {});

  [[nodiscard]] static UsnJournalResult<void>
    validateCheckpoint(const UsnJournalState& state, const UsnCheckpoint& checkpoint) noexcept;

  [[nodiscard]] static UsnChangeKind classifyReasons(std::uint32_t reasons) noexcept;

  // Parses only the bytes FSCTL_READ_USN_JOURNAL returned, including the leading USN.
  // Platform-independent, so tests can feed it malformed buffers directly.
  [[nodiscard]] static UsnJournalResult<UsnParsedBuffer> parseReadBuffer(
    std::span<const std::byte> buffer,
    VolumeSerial volumeSerial,
    std::size_t maxRecords = UsnReadOptions::kMaximumRecords,
    const std::atomic_bool* cancellationToken = nullptr);
};

}  // namespace dedup
