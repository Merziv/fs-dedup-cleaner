#include "UsnJournal.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <winioctl.h>
#endif

namespace dedup {
namespace {

constexpr std::size_t kReadBufferPrefixBytes = sizeof(std::int64_t);
constexpr std::size_t kCommonHeaderBytes = 8U;
constexpr std::size_t kV2FixedBytes = 60U;
constexpr std::size_t kV3FixedBytes = 76U;

constexpr std::uint32_t kReasonDataOverwrite = 0x00000001U;
constexpr std::uint32_t kReasonDataExtend = 0x00000002U;
constexpr std::uint32_t kReasonDataTruncation = 0x00000004U;
constexpr std::uint32_t kReasonNamedDataOverwrite = 0x00000010U;
constexpr std::uint32_t kReasonNamedDataExtend = 0x00000020U;
constexpr std::uint32_t kReasonNamedDataTruncation = 0x00000040U;
constexpr std::uint32_t kReasonFileCreate = 0x00000100U;
constexpr std::uint32_t kReasonFileDelete = 0x00000200U;
constexpr std::uint32_t kReasonRenameOldName = 0x00001000U;
constexpr std::uint32_t kReasonRenameNewName = 0x00002000U;
constexpr std::uint32_t kReasonHardLinkChange = 0x00010000U;
constexpr std::uint32_t kReasonReparsePointChange = 0x00100000U;
constexpr std::uint32_t kReasonStreamChange = 0x00200000U;
constexpr std::uint32_t kDataReasonMask =
  kReasonDataOverwrite | kReasonDataExtend | kReasonDataTruncation | kReasonNamedDataOverwrite
  | kReasonNamedDataExtend | kReasonNamedDataTruncation | kReasonStreamChange;
constexpr std::uint32_t kRequestedReasonMask = kDataReasonMask | kReasonFileCreate
                                               | kReasonFileDelete | kReasonRenameOldName
                                               | kReasonRenameNewName | kReasonHardLinkChange
                                               | kReasonReparsePointChange;

[[nodiscard]] constexpr UsnJournalError
  makeError(const UsnJournalErrorCode code, const std::uint32_t nativeError = 0U) noexcept
{
  return UsnJournalError{code, nativeError};
}

[[nodiscard]] bool cancellationRequested(const std::atomic_bool* token) noexcept
{
  return token != nullptr && token->load(std::memory_order_acquire);
}

template<typename T>
[[nodiscard]] bool
  readScalar(const std::span<const std::byte> bytes, const std::size_t offset, T& value) noexcept
{
  static_assert(std::is_trivially_copyable_v<T>);
  if (offset > bytes.size() || sizeof(T) > bytes.size() - offset) return false;
  std::memcpy(&value, bytes.data() + offset, sizeof(T));
  return true;
}

struct ParsedRecord
{
  UsnChangeRecord change;
  std::size_t length{};
};

[[nodiscard]] UsnJournalResult<ParsedRecord>
  parseRecord(const std::span<const std::byte> bytes, const VolumeSerial volumeSerial)
{
  if (bytes.size() < kCommonHeaderBytes)
  {
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
  }

  std::uint32_t recordLength = 0U;
  std::uint16_t majorVersion = 0U;
  std::uint16_t minorVersion = 0U;
  if (
    !readScalar(bytes, 0U, recordLength) || !readScalar(bytes, 4U, majorVersion)
    || !readScalar(bytes, 6U, minorVersion))
  {
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
  }

  if (majorVersion != 2U && majorVersion != 3U)
  {
    return std::unexpected(makeError(UsnJournalErrorCode::UnsupportedRecordVersion));
  }

  const std::size_t fixedBytes = majorVersion == 2U ? kV2FixedBytes : kV3FixedBytes;
  if (
    recordLength < fixedBytes || (recordLength & 7U) != 0U
    || static_cast<std::size_t>(recordLength) > bytes.size())
  {
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
  }

  const auto record = bytes.first(static_cast<std::size_t>(recordLength));
  const std::size_t fileIdOffset = 8U;
  const std::size_t fileIdBytes = majorVersion == 2U ? 8U : 16U;
  const std::size_t parentIdOffset = majorVersion == 2U ? 16U : 24U;
  const std::size_t usnOffset = majorVersion == 2U ? 24U : 40U;
  const std::size_t timestampOffset = majorVersion == 2U ? 32U : 48U;
  const std::size_t reasonOffset = majorVersion == 2U ? 40U : 56U;
  const std::size_t attributesOffset = majorVersion == 2U ? 52U : 68U;
  const std::size_t fileNameLengthOffset = majorVersion == 2U ? 56U : 72U;
  const std::size_t fileNameOffsetOffset = majorVersion == 2U ? 58U : 74U;

  UsnChangeRecord change;
  change.key.volumeSerial = volumeSerial;
  change.parentKey.volumeSerial = volumeSerial;
  if (
    fileIdOffset > record.size() || fileIdBytes > record.size() - fileIdOffset
    || parentIdOffset > record.size() || fileIdBytes > record.size() - parentIdOffset)
  {
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
  }
  std::memcpy(change.key.fileId.data(), record.data() + fileIdOffset, fileIdBytes);
  std::memcpy(change.parentKey.fileId.data(), record.data() + parentIdOffset, fileIdBytes);

  std::uint16_t fileNameLength = 0U;
  std::uint16_t fileNameOffset = 0U;
  if (
    !readScalar(record, usnOffset, change.usn)
    || !readScalar(record, timestampOffset, change.timestamp100ns)
    || !readScalar(record, reasonOffset, change.nativeReasons)
    || !readScalar(record, attributesOffset, change.fileAttributes)
    || !readScalar(record, fileNameLengthOffset, fileNameLength)
    || !readScalar(record, fileNameOffsetOffset, fileNameOffset))
  {
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
  }

  const std::size_t nameOffset = fileNameOffset;
  const std::size_t nameBytes = fileNameLength;
  if (
    change.usn < 0 || nameOffset < fixedBytes || (nameOffset & 1U) != 0U || (nameBytes & 1U) != 0U
    || nameOffset > record.size() || nameBytes > record.size() - nameOffset)
  {
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
  }

  static_assert(sizeof(char16_t) == 2U);
  change.fileName.resize(nameBytes / sizeof(char16_t));
  if (nameBytes != 0U)
  {
    std::memcpy(change.fileName.data(), record.data() + nameOffset, nameBytes);
  }
  change.kinds = UsnJournal::classifyReasons(change.nativeReasons);
  change.recordMajorVersion = majorVersion;
  change.recordMinorVersion = minorVersion;
  return ParsedRecord{std::move(change), record.size()};
}

#ifdef _WIN32

class UniqueHandle final
{
public:
  UniqueHandle() noexcept = default;
  explicit UniqueHandle(HANDLE handle) noexcept : m_handle(handle)
  {}
  ~UniqueHandle()
  {
    reset();
  }

  UniqueHandle(const UniqueHandle&) = delete;
  UniqueHandle& operator=(const UniqueHandle&) = delete;
  UniqueHandle(UniqueHandle&& other) noexcept : m_handle(other.release())
  {}
  UniqueHandle& operator=(UniqueHandle&& other) noexcept
  {
    if (this != &other) reset(other.release());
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
  [[nodiscard]] HANDLE release() noexcept
  {
    return std::exchange(m_handle, INVALID_HANDLE_VALUE);
  }
  void reset(const HANDLE replacement = INVALID_HANDLE_VALUE) noexcept
  {
    if (valid()) CloseHandle(m_handle);
    m_handle = replacement;
  }

private:
  HANDLE m_handle{INVALID_HANDLE_VALUE};
};

struct VolumeDescriptor
{
  std::wstring rootPath;
  std::wstring devicePath;
  VolumeSerial volumeSerial{};
};

struct OpenedJournal
{
  UniqueHandle handle;
  UsnJournalState state;
};

[[nodiscard]] bool
  startsWithAsciiInsensitive(const std::wstring_view value, const std::wstring_view prefix) noexcept
{
  if (value.size() < prefix.size()) return false;
  for (std::size_t index = 0; index < prefix.size(); ++index)
  {
    wchar_t left = value[index];
    wchar_t right = prefix[index];
    if (left >= L'A' && left <= L'Z') left = static_cast<wchar_t>(left - L'A' + L'a');
    if (right >= L'A' && right <= L'Z') right = static_cast<wchar_t>(right - L'A' + L'a');
    if (left != right) return false;
  }
  return true;
}

[[nodiscard]] bool isUncPath(const std::wstring_view path) noexcept
{
  if (startsWithAsciiInsensitive(path, L"\\\\?\\UNC\\")) return true;
  return path.size() >= 2U && path[0] == L'\\' && path[1] == L'\\'
         && !startsWithAsciiInsensitive(path, L"\\\\?\\")
         && !startsWithAsciiInsensitive(path, L"\\\\.\\");
}

[[nodiscard]] UsnJournalError
  nativeCapabilityError(const DWORD error, const UsnJournalErrorCode fallbackCode) noexcept
{
  if (error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD)
    return makeError(UsnJournalErrorCode::AccessDenied, error);
  if (
    error == ERROR_JOURNAL_NOT_ACTIVE || error == ERROR_JOURNAL_DELETE_IN_PROGRESS
    || error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED)
    return makeError(UsnJournalErrorCode::JournalUnavailable, error);
  return makeError(fallbackCode, error);
}

[[nodiscard]] UsnJournalResult<std::wstring> absoluteLocalPath(const std::filesystem::path& path)
{
  std::wstring native = path.native();
  if (native.empty())
    return std::unexpected(makeError(UsnJournalErrorCode::InvalidPath, ERROR_INVALID_NAME));
  if (native.size() > 32767U)
    return std::unexpected(makeError(UsnJournalErrorCode::InvalidPath, ERROR_FILENAME_EXCED_RANGE));

  std::replace(native.begin(), native.end(), L'/', L'\\');
  if (isUncPath(native))
    return std::unexpected(makeError(UsnJournalErrorCode::UncPath, ERROR_NOT_SUPPORTED));

  if (native.size() >= 6U && startsWithAsciiInsensitive(native, L"\\\\.\\") && native[5] == L':')
  {
    native = std::wstring{native[4], L':', L'\\'};
  }
  else if (native.size() == 2U && native[1] == L':')
  {
    native.push_back(L'\\');
  }

  if (startsWithAsciiInsensitive(native, L"\\\\?\\")) return native;

  const DWORD required = GetFullPathNameW(native.c_str(), 0U, nullptr, nullptr);
  if (required == 0U || required > 32767U)
  {
    const DWORD error = GetLastError();
    return std::unexpected(makeError(
      UsnJournalErrorCode::InvalidPath, error == ERROR_SUCCESS ? ERROR_INVALID_NAME : error));
  }

  std::vector<wchar_t> buffer(static_cast<std::size_t>(required) + 1U, L'\0');
  const DWORD written =
    GetFullPathNameW(native.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
  if (written == 0U || written >= buffer.size())
    return std::unexpected(makeError(UsnJournalErrorCode::InvalidPath, GetLastError()));
  return std::wstring(buffer.data(), written);
}

[[nodiscard]] UsnJournalResult<VolumeDescriptor>
  describeVolume(const std::filesystem::path& path, const std::atomic_bool* cancellationToken)
{
  if (cancellationRequested(cancellationToken))
    return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));

  auto absolute = absoluteLocalPath(path);
  if (!absolute) return std::unexpected(absolute.error());

  std::vector<wchar_t> rootBuffer(32768U, L'\0');
  if (!GetVolumePathNameW(
        absolute->c_str(), rootBuffer.data(), static_cast<DWORD>(rootBuffer.size())))
  {
    return std::unexpected(
      nativeCapabilityError(GetLastError(), UsnJournalErrorCode::VolumeUnavailable));
  }
  std::wstring rootPath(rootBuffer.data());
  if (isUncPath(rootPath))
    return std::unexpected(makeError(UsnJournalErrorCode::UncPath, ERROR_NOT_SUPPORTED));

  std::array<wchar_t, 64U> fileSystemName{};
  if (!GetVolumeInformationW(
        rootPath.c_str(),
        nullptr,
        0U,
        nullptr,
        nullptr,
        nullptr,
        fileSystemName.data(),
        static_cast<DWORD>(fileSystemName.size())))
  {
    return std::unexpected(
      nativeCapabilityError(GetLastError(), UsnJournalErrorCode::VolumeUnavailable));
  }
  if (!startsWithAsciiInsensitive(fileSystemName.data(), L"NTFS") || fileSystemName[4] != L'\0')
  {
    return std::unexpected(makeError(UsnJournalErrorCode::NonNtfsVolume));
  }

  std::array<wchar_t, 128U> volumeName{};
  if (!GetVolumeNameForVolumeMountPointW(
        rootPath.c_str(), volumeName.data(), static_cast<DWORD>(volumeName.size())))
  {
    return std::unexpected(
      nativeCapabilityError(GetLastError(), UsnJournalErrorCode::VolumeUnavailable));
  }
  std::wstring devicePath(volumeName.data());
  while (!devicePath.empty() && (devicePath.back() == L'\\' || devicePath.back() == L'/'))
    devicePath.pop_back();

  constexpr DWORD shareMode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  UniqueHandle rootHandle(CreateFileW(
    rootPath.c_str(),
    FILE_READ_ATTRIBUTES,
    shareMode,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_BACKUP_SEMANTICS,
    nullptr));
  if (!rootHandle.valid())
  {
    return std::unexpected(
      nativeCapabilityError(GetLastError(), UsnJournalErrorCode::VolumeUnavailable));
  }

  FILE_ID_INFO rootIdentity{};
  if (!GetFileInformationByHandleEx(
        rootHandle.get(), FileIdInfo, &rootIdentity, static_cast<DWORD>(sizeof(rootIdentity))))
  {
    return std::unexpected(
      nativeCapabilityError(GetLastError(), UsnJournalErrorCode::VolumeUnavailable));
  }

  return VolumeDescriptor{
    std::move(rootPath),
    std::move(devicePath),
    static_cast<VolumeSerial>(rootIdentity.VolumeSerialNumber)};
}

[[nodiscard]] UsnJournalResult<OpenedJournal>
  openJournal(const std::filesystem::path& path, const std::atomic_bool* cancellationToken)
{
  auto descriptor = describeVolume(path, cancellationToken);
  if (!descriptor) return std::unexpected(descriptor.error());
  if (cancellationRequested(cancellationToken))
    return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));

  constexpr DWORD shareMode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  UniqueHandle volumeHandle(CreateFileW(
    descriptor->devicePath.c_str(), GENERIC_READ, shareMode, nullptr, OPEN_EXISTING, 0U, nullptr));
  if (!volumeHandle.valid())
  {
    return std::unexpected(
      nativeCapabilityError(GetLastError(), UsnJournalErrorCode::VolumeUnavailable));
  }

  if (cancellationRequested(cancellationToken))
    return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));

  USN_JOURNAL_DATA_V1 data{};
  DWORD bytesReturned = 0U;
  if (!DeviceIoControl(
        volumeHandle.get(),
        FSCTL_QUERY_USN_JOURNAL,
        nullptr,
        0U,
        &data,
        static_cast<DWORD>(sizeof(data)),
        &bytesReturned,
        nullptr))
  {
    return std::unexpected(
      nativeCapabilityError(GetLastError(), UsnJournalErrorCode::JournalUnavailable));
  }
  if (bytesReturned < sizeof(USN_JOURNAL_DATA_V0))
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));

  const bool hasVersionRange =
    bytesReturned >= offsetof(USN_JOURNAL_DATA_V1, MaxSupportedMajorVersion)
                       + sizeof(data.MaxSupportedMajorVersion);
  UsnJournalState state;
  state.volumeSerial = descriptor->volumeSerial;
  state.journalId = static_cast<std::uint64_t>(data.UsnJournalID);
  state.firstUsn = static_cast<std::int64_t>(data.FirstUsn);
  state.nextUsn = static_cast<std::int64_t>(data.NextUsn);
  state.lowestValidUsn = static_cast<std::int64_t>(data.LowestValidUsn);
  state.minSupportedMajorVersion = hasVersionRange ? data.MinSupportedMajorVersion : 2U;
  state.maxSupportedMajorVersion = hasVersionRange ? data.MaxSupportedMajorVersion : 2U;

  if (
    state.firstUsn < 0 || state.nextUsn < state.firstUsn || state.lowestValidUsn < 0
    || state.lowestValidUsn > state.nextUsn)
  {
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
  }
  if (
    state.maxSupportedMajorVersion < 2U || state.minSupportedMajorVersion > 3U
    || state.minSupportedMajorVersion > state.maxSupportedMajorVersion)
  {
    return std::unexpected(makeError(UsnJournalErrorCode::UnsupportedRecordVersion));
  }

  return OpenedJournal{std::move(volumeHandle), state};
}

[[nodiscard]] UsnJournalError readNativeError(const DWORD error) noexcept
{
  if (error == ERROR_JOURNAL_ENTRY_DELETED)
    return makeError(UsnJournalErrorCode::JournalWrapped, error);
  return nativeCapabilityError(error, UsnJournalErrorCode::NativeReadFailed);
}

#endif

[[nodiscard]] UsnJournalResult<void> validateOptions(const UsnReadOptions& options) noexcept
{
  if (
    options.bufferBytes < UsnReadOptions::kMinimumBufferBytes
    || options.bufferBytes > UsnReadOptions::kMaximumBufferBytes || options.maxRecords == 0U
    || options.maxRecords > UsnReadOptions::kMaximumRecords || options.maxBatches == 0U
    || options.maxBatches > UsnReadOptions::kMaximumBatches
    || options.maxBytes < UsnReadOptions::kMinimumBufferBytes
    || options.maxBytes > UsnReadOptions::kMaximumBytes)
  {
    return std::unexpected(makeError(UsnJournalErrorCode::InvalidArgument));
  }
  return {};
}

}  // namespace

std::size_t VolumeFileIdHash::operator()(const VolumeFileId& value) const noexcept
{
  constexpr std::size_t offset = sizeof(std::size_t) == 8U ? 1469598103934665603ULL : 2166136261U;
  constexpr std::size_t prime = sizeof(std::size_t) == 8U ? 1099511628211ULL : 16777619U;
  std::size_t hash = offset;
  const auto mix = [&hash](const std::byte byte) {
    hash ^= static_cast<std::size_t>(std::to_integer<unsigned int>(byte));
    hash *= prime;
  };
  const auto* volumeBytes = reinterpret_cast<const std::byte*>(&value.volumeSerial);
  for (std::size_t index = 0; index < sizeof(value.volumeSerial); ++index)
    mix(volumeBytes[index]);
  for (const std::byte byte : value.fileId)
    mix(byte);
  return hash;
}

UsnChangeKind UsnJournal::classifyReasons(const std::uint32_t reasons) noexcept
{
  UsnChangeKind kinds = UsnChangeKind::None;
  if ((reasons & kReasonFileCreate) != 0U) kinds |= UsnChangeKind::Create;
  if ((reasons & kReasonFileDelete) != 0U) kinds |= UsnChangeKind::Delete;
  if ((reasons & kReasonRenameOldName) != 0U) kinds |= UsnChangeKind::RenameFrom;
  if ((reasons & kReasonRenameNewName) != 0U) kinds |= UsnChangeKind::RenameTo;
  if ((reasons & kDataReasonMask) != 0U) kinds |= UsnChangeKind::DataChange;
  if ((reasons & kReasonHardLinkChange) != 0U) kinds |= UsnChangeKind::HardLinkChange;
  if ((reasons & kReasonReparsePointChange) != 0U) kinds |= UsnChangeKind::ReparsePointChange;
  return kinds;
}

UsnJournalResult<UsnParsedBuffer> UsnJournal::parseReadBuffer(
  const std::span<const std::byte> buffer,
  const VolumeSerial volumeSerial,
  const std::size_t maxRecords,
  const std::atomic_bool* cancellationToken)
{
  if (cancellationRequested(cancellationToken))
    return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));
  if (buffer.size() < kReadBufferPrefixBytes)
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));

  UsnParsedBuffer parsed;
  if (!readScalar(buffer, 0U, parsed.returnedNextUsn) || parsed.returnedNextUsn < 0)
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));

  const std::size_t possibleRecords =
    buffer.size() <= kReadBufferPrefixBytes
      ? 0U
      : (buffer.size() - kReadBufferPrefixBytes) / kV2FixedBytes + 1U;
  parsed.changes.reserve(std::min(maxRecords, possibleRecords));

  std::size_t offset = kReadBufferPrefixBytes;
  std::optional<std::int64_t> previousUsn;
  while (offset < buffer.size())
  {
    if (cancellationRequested(cancellationToken))
      return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));

    auto record = parseRecord(buffer.subspan(offset), volumeSerial);
    if (!record) return std::unexpected(record.error());
    if (
      record->change.usn >= parsed.returnedNextUsn
      || (previousUsn.has_value() && record->change.usn <= *previousUsn))
    {
      return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
    }

    if (parsed.recordsConsumed == maxRecords)
    {
      parsed.resumeUsn = record->change.usn;
      parsed.complete = false;
      return parsed;
    }

    previousUsn = record->change.usn;
    offset += record->length;
    ++parsed.recordsConsumed;
    parsed.changes.push_back(std::move(record->change));
  }

  parsed.resumeUsn = parsed.returnedNextUsn;
  parsed.complete = true;
  return parsed;
}

UsnJournalResult<void> UsnJournal::validateCheckpoint(
  const UsnJournalState& state, const UsnCheckpoint& checkpoint) noexcept
{
  if (
    state.firstUsn < 0 || state.nextUsn < state.firstUsn || state.lowestValidUsn < 0
    || state.lowestValidUsn > state.nextUsn)
  {
    return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
  }
  if (checkpoint.journalId != state.journalId)
    return std::unexpected(makeError(UsnJournalErrorCode::JournalReplaced));

  const std::int64_t oldestAvailable = std::max(state.firstUsn, state.lowestValidUsn);
  if (checkpoint.nextUsn < oldestAvailable)
    return std::unexpected(makeError(UsnJournalErrorCode::JournalWrapped));
  if (checkpoint.nextUsn > state.nextUsn)
    return std::unexpected(makeError(UsnJournalErrorCode::CheckpointAhead));
  return {};
}

UsnJournalResult<UsnJournalState>
  UsnJournal::query(const std::filesystem::path& path, const std::atomic_bool* cancellationToken)
{
#ifdef _WIN32
  auto opened = openJournal(path, cancellationToken);
  if (!opened) return std::unexpected(opened.error());
  return opened->state;
#else
  static_cast<void>(path);
  if (cancellationRequested(cancellationToken))
    return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));
  return std::unexpected(makeError(UsnJournalErrorCode::UnsupportedPlatform));
#endif
}

UsnJournalResult<std::filesystem::path> UsnJournal::resolvePathByFileId(
  const std::filesystem::path& pathOnVolume,
  const VolumeFileId& identity,
  const std::atomic_bool* cancellationToken)
{
#ifdef _WIN32
  if (cancellationRequested(cancellationToken))
    return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));

  auto descriptor = describeVolume(pathOnVolume, cancellationToken);
  if (!descriptor) return std::unexpected(descriptor.error());
  if (descriptor->volumeSerial != identity.volumeSerial)
    return std::unexpected(makeError(UsnJournalErrorCode::IdentityUnavailable));

  constexpr DWORD shareMode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  UniqueHandle volumeHandle(CreateFileW(
    descriptor->devicePath.c_str(), GENERIC_READ, shareMode, nullptr, OPEN_EXISTING, 0U, nullptr));
  if (!volumeHandle.valid())
  {
    return std::unexpected(
      nativeCapabilityError(GetLastError(), UsnJournalErrorCode::IdentityUnavailable));
  }

  FILE_ID_DESCRIPTOR fileIdDescriptor{};
  fileIdDescriptor.dwSize = sizeof(fileIdDescriptor);
  fileIdDescriptor.Type = ExtendedFileIdType;
  static_assert(sizeof(fileIdDescriptor.ExtendedFileId.Identifier) == sizeof(identity.fileId));
  std::memcpy(
    fileIdDescriptor.ExtendedFileId.Identifier, identity.fileId.data(), identity.fileId.size());

  UniqueHandle fileHandle(OpenFileById(
    volumeHandle.get(),
    &fileIdDescriptor,
    FILE_READ_ATTRIBUTES,
    shareMode,
    nullptr,
    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT));
  if (!fileHandle.valid())
    return std::unexpected(makeError(UsnJournalErrorCode::IdentityUnavailable, GetLastError()));
  if (cancellationRequested(cancellationToken))
    return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));

  constexpr DWORD pathFlags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
  const DWORD required = GetFinalPathNameByHandleW(fileHandle.get(), nullptr, 0U, pathFlags);
  if (required == 0U || required > 32767U)
    return std::unexpected(makeError(UsnJournalErrorCode::IdentityUnavailable, GetLastError()));

  std::vector<wchar_t> buffer(static_cast<std::size_t>(required) + 1U, L'\0');
  const DWORD written = GetFinalPathNameByHandleW(
    fileHandle.get(), buffer.data(), static_cast<DWORD>(buffer.size()), pathFlags);
  if (written == 0U || written >= buffer.size())
    return std::unexpected(makeError(UsnJournalErrorCode::IdentityUnavailable, GetLastError()));
  return std::filesystem::path(std::wstring(buffer.data(), written));
#else
  static_cast<void>(pathOnVolume);
  static_cast<void>(identity);
  if (cancellationRequested(cancellationToken))
    return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));
  return std::unexpected(makeError(UsnJournalErrorCode::UnsupportedPlatform));
#endif
}

UsnJournalResult<UsnReadPage> UsnJournal::readSince(
  const std::filesystem::path& path, const UsnCheckpoint& checkpoint, const UsnReadOptions& options)
{
  auto validOptions = validateOptions(options);
  if (!validOptions) return std::unexpected(validOptions.error());
  if (cancellationRequested(options.cancellationToken))
    return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));

#ifdef _WIN32
  auto opened = openJournal(path, options.cancellationToken);
  if (!opened) return std::unexpected(opened.error());

  auto validCheckpoint = validateCheckpoint(opened->state, checkpoint);
  if (!validCheckpoint) return std::unexpected(validCheckpoint.error());

  UsnReadPage page;
  page.journal = opened->state;
  page.checkpoint = checkpoint;
  page.changes.reserve(std::min<std::size_t>(options.maxRecords, 4096U));

  const std::int64_t targetNextUsn =
    options.targetNextUsn > 0 ? options.targetNextUsn : opened->state.nextUsn;
  if (targetNextUsn < checkpoint.nextUsn || targetNextUsn > opened->state.nextUsn)
    return std::unexpected(makeError(UsnJournalErrorCode::CheckpointAhead));
  std::int64_t currentUsn = checkpoint.nextUsn;
  while (currentUsn < targetNextUsn)
  {
    if (cancellationRequested(options.cancellationToken))
      return std::unexpected(makeError(UsnJournalErrorCode::Cancelled));
    if (
      page.recordsRead == options.maxRecords || page.batchesRead == options.maxBatches
      || options.maxBytes - page.bytesRead < UsnReadOptions::kMinimumBufferBytes)
    {
      page.checkpoint = UsnCheckpoint{opened->state.journalId, currentUsn};
      page.complete = false;
      return page;
    }

    const auto remainingByteBudget = options.maxBytes - page.bytesRead;
    const std::size_t bufferBytes =
      static_cast<std::size_t>(std::min<std::uint64_t>(options.bufferBytes, remainingByteBudget));
    std::vector<std::byte> buffer(bufferBytes);

    READ_USN_JOURNAL_DATA_V1 readData{};
    readData.StartUsn = static_cast<USN>(currentUsn);
    readData.ReasonMask = static_cast<DWORD>(kRequestedReasonMask);
    readData.ReturnOnlyOnClose = FALSE;
    readData.Timeout = 0U;
    readData.BytesToWaitFor = 0U;
    readData.UsnJournalID = static_cast<DWORDLONG>(opened->state.journalId);
    readData.MinMajorVersion = 2U;
    readData.MaxMajorVersion = 3U;

    DWORD bytesReturned = 0U;
    if (!DeviceIoControl(
          opened->handle.get(),
          FSCTL_READ_USN_JOURNAL,
          &readData,
          static_cast<DWORD>(sizeof(readData)),
          buffer.data(),
          static_cast<DWORD>(buffer.size()),
          &bytesReturned,
          nullptr))
    {
      return std::unexpected(readNativeError(GetLastError()));
    }
    ++page.batchesRead;
    page.bytesRead += bytesReturned;

    auto parsed = parseReadBuffer(
      std::span<const std::byte>(buffer.data(), bytesReturned),
      opened->state.volumeSerial,
      options.maxRecords - page.recordsRead,
      options.cancellationToken);
    if (!parsed) return std::unexpected(parsed.error());

    for (UsnChangeRecord& change : parsed->changes)
    {
      if (change.usn < currentUsn)
        return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
      if (change.usn < targetNextUsn) page.changes.push_back(std::move(change));
    }
    page.recordsRead += parsed->recordsConsumed;

    if (!parsed->complete)
    {
      if (parsed->resumeUsn >= targetNextUsn)
      {
        currentUsn = targetNextUsn;
        break;
      }
      if (parsed->resumeUsn <= currentUsn)
        return std::unexpected(makeError(UsnJournalErrorCode::MalformedJournalData));
      currentUsn = parsed->resumeUsn;
      page.checkpoint = UsnCheckpoint{opened->state.journalId, currentUsn};
      page.complete = false;
      return page;
    }

    if (parsed->returnedNextUsn <= currentUsn)
      return std::unexpected(makeError(UsnJournalErrorCode::NativeReadFailed));
    currentUsn = std::min(parsed->returnedNextUsn, targetNextUsn);
  }

  page.checkpoint = UsnCheckpoint{opened->state.journalId, targetNextUsn};
  page.complete = true;
  return page;
#else
  static_cast<void>(path);
  static_cast<void>(checkpoint);
  return std::unexpected(makeError(UsnJournalErrorCode::UnsupportedPlatform));
#endif
}

}  // namespace dedup
