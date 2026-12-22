#include "UsnJournal.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using dedup::FileId128;
using dedup::UsnChangeKind;
using dedup::UsnJournal;
using dedup::UsnJournalErrorCode;

constexpr std::uint32_t kDataOverwrite = 0x00000001U;
constexpr std::uint32_t kNamedDataExtend = 0x00000020U;
constexpr std::uint32_t kFileCreate = 0x00000100U;
constexpr std::uint32_t kFileDelete = 0x00000200U;
constexpr std::uint32_t kRenameOldName = 0x00001000U;
constexpr std::uint32_t kRenameNewName = 0x00002000U;
constexpr std::uint32_t kHardLinkChange = 0x00010000U;
constexpr std::uint32_t kReparsePointChange = 0x00100000U;

void expect(const bool condition, const std::string_view message)
{
  if (!condition) throw std::runtime_error(std::string(message));
}

template<typename T>
void writeScalar(std::vector<std::byte>& bytes, const std::size_t offset, const T value)
{
  expect(offset <= bytes.size() && sizeof(T) <= bytes.size() - offset, "test write is in range");
  std::memcpy(bytes.data() + offset, &value, sizeof(T));
}

[[nodiscard]] std::size_t align8(const std::size_t value)
{
  return (value + 7U) & ~std::size_t{7U};
}

[[nodiscard]] FileId128 sequentialId(const unsigned int first)
{
  FileId128 id{};
  for (std::size_t index = 0; index < id.size(); ++index)
    id[index] = static_cast<std::byte>((first + index) & 0xffU);
  return id;
}

[[nodiscard]] FileId128 idFrom64(const std::uint64_t value)
{
  FileId128 id{};
  std::memcpy(id.data(), &value, sizeof(value));
  return id;
}

[[nodiscard]] std::vector<std::byte> makeV2Record(
  const std::uint64_t fileId,
  const std::uint64_t parentId,
  const std::int64_t usn,
  const std::uint32_t reasons,
  const std::u16string_view name)
{
  constexpr std::size_t fixedBytes = 60U;
  const std::size_t nameBytes = name.size() * sizeof(char16_t);
  const std::size_t recordBytes = align8(fixedBytes + nameBytes);
  std::vector<std::byte> record(recordBytes);
  writeScalar(record, 0U, static_cast<std::uint32_t>(recordBytes));
  writeScalar(record, 4U, std::uint16_t{2U});
  writeScalar(record, 6U, std::uint16_t{0U});
  writeScalar(record, 8U, fileId);
  writeScalar(record, 16U, parentId);
  writeScalar(record, 24U, usn);
  writeScalar(record, 32U, usn * 10);
  writeScalar(record, 40U, reasons);
  writeScalar(record, 52U, std::uint32_t{0x20U});
  writeScalar(record, 56U, static_cast<std::uint16_t>(nameBytes));
  writeScalar(record, 58U, static_cast<std::uint16_t>(fixedBytes));
  if (nameBytes != 0U) std::memcpy(record.data() + fixedBytes, name.data(), nameBytes);
  return record;
}

[[nodiscard]] std::vector<std::byte> makeV3Record(
  const FileId128& fileId,
  const FileId128& parentId,
  const std::int64_t usn,
  const std::uint32_t reasons,
  const std::u16string_view name)
{
  constexpr std::size_t fixedBytes = 76U;
  const std::size_t nameBytes = name.size() * sizeof(char16_t);
  const std::size_t recordBytes = align8(fixedBytes + nameBytes);
  std::vector<std::byte> record(recordBytes);
  writeScalar(record, 0U, static_cast<std::uint32_t>(recordBytes));
  writeScalar(record, 4U, std::uint16_t{3U});
  writeScalar(record, 6U, std::uint16_t{0U});
  std::memcpy(record.data() + 8U, fileId.data(), fileId.size());
  std::memcpy(record.data() + 24U, parentId.data(), parentId.size());
  writeScalar(record, 40U, usn);
  writeScalar(record, 48U, usn * 10);
  writeScalar(record, 56U, reasons);
  writeScalar(record, 68U, std::uint32_t{0x10U});
  writeScalar(record, 72U, static_cast<std::uint16_t>(nameBytes));
  writeScalar(record, 74U, static_cast<std::uint16_t>(fixedBytes));
  if (nameBytes != 0U) std::memcpy(record.data() + fixedBytes, name.data(), nameBytes);
  return record;
}

[[nodiscard]] std::vector<std::byte>
  makeReadBuffer(const std::int64_t nextUsn, const std::vector<std::vector<std::byte>>& records)
{
  std::vector<std::byte> buffer(sizeof(nextUsn));
  writeScalar(buffer, 0U, nextUsn);
  for (const auto& record : records)
    buffer.insert(buffer.end(), record.begin(), record.end());
  return buffer;
}

void testParsesMixedV2V3AndReasons()
{
  constexpr dedup::VolumeSerial volume = 0x1020304050607080ULL;
  constexpr std::uint64_t v2File = 0x0102030405060708ULL;
  constexpr std::uint64_t v2Parent = 0x1112131415161718ULL;
  const FileId128 v3File = sequentialId(0x20U);
  const FileId128 v3Parent = sequentialId(0x50U);
  const auto buffer = makeReadBuffer(
    300,
    {makeV2Record(v2File, v2Parent, 100, kFileCreate | kDataOverwrite, u"alpha.txt"),
     makeV3Record(
       v3File,
       v3Parent,
       200,
       kFileDelete | kRenameOldName | kRenameNewName | kNamedDataExtend,
       u"beta.bin")});

  auto parsed = UsnJournal::parseReadBuffer(buffer, volume, 8U);
  expect(parsed.has_value(), "mixed V2/V3 buffer parses");
  expect(parsed->complete, "mixed buffer is complete");
  expect(parsed->returnedNextUsn == 300 && parsed->resumeUsn == 300, "next USN is retained");
  expect(parsed->recordsConsumed == 2U && parsed->changes.size() == 2U, "two records emitted");

  const auto& v2 = parsed->changes[0];
  expect(v2.key.volumeSerial == volume && v2.key.fileId == idFrom64(v2File), "V2 key promoted");
  expect(v2.parentKey.fileId == idFrom64(v2Parent), "V2 parent promoted");
  expect(v2.fileName == u"alpha.txt" && v2.recordMajorVersion == 2U, "V2 name/version");
  expect(dedup::hasUsnChangeKind(v2.kinds, UsnChangeKind::Create), "create classified");
  expect(dedup::hasUsnChangeKind(v2.kinds, UsnChangeKind::DataChange), "data classified");

  const auto& v3 = parsed->changes[1];
  expect(v3.key.fileId == v3File && v3.parentKey.fileId == v3Parent, "V3 IDs retained");
  expect(v3.fileName == u"beta.bin" && v3.recordMajorVersion == 3U, "V3 name/version");
  expect(dedup::hasUsnChangeKind(v3.kinds, UsnChangeKind::Delete), "delete classified");
  expect(dedup::hasUsnChangeKind(v3.kinds, UsnChangeKind::RenameFrom), "rename-from classified");
  expect(dedup::hasUsnChangeKind(v3.kinds, UsnChangeKind::RenameTo), "rename-to classified");
  expect(dedup::hasUsnChangeKind(v3.kinds, UsnChangeKind::DataChange), "named data classified");

  // USN_REASON_STREAM_CHANGE is 0x00200000 (winioctl.h); 0x02000000 is no USN reason.
  const auto streamBuffer = makeReadBuffer(
    500,
    {makeV2Record(v2File, v2Parent, 400, 0x00200000U, u"stream.txt"),
     makeV2Record(v2File, v2Parent, 450, 0x02000000U, u"undefined.txt")});
  auto streamParsed = UsnJournal::parseReadBuffer(streamBuffer, volume, 8U);
  expect(streamParsed.has_value() && streamParsed->changes.size() == 2U, "stream records parse");
  expect(
    dedup::hasUsnChangeKind(streamParsed->changes[0].kinds, UsnChangeKind::DataChange),
    "stream change classified as data");
  expect(streamParsed->changes[1].kinds == UsnChangeKind::None, "undefined reason bit is not data");

  dedup::VolumeFileIdHash hash;
  expect(hash(v2.key) == hash(v2.key), "volume/file key is hashable");
}

void testCheckpointFallbackDecisions()
{
  dedup::UsnJournalState state;
  state.volumeSerial = 9U;
  state.journalId = 77U;
  state.firstUsn = 100;
  state.lowestValidUsn = 120;
  state.nextUsn = 500;
  state.minSupportedMajorVersion = 2U;
  state.maxSupportedMajorVersion = 3U;

  expect(
    UsnJournal::validateCheckpoint(state, {77U, 120}).has_value(), "valid checkpoint accepted");

  auto replaced = UsnJournal::validateCheckpoint(state, {78U, 120});
  expect(
    !replaced && replaced.error().code == UsnJournalErrorCode::JournalReplaced, "ID replacement");
  expect(replaced.error().requiresFullTraversal(), "replacement requires traversal");

  auto wrapped = UsnJournal::validateCheckpoint(state, {77U, 119});
  expect(!wrapped && wrapped.error().code == UsnJournalErrorCode::JournalWrapped, "wrap detected");
  expect(wrapped.error().requiresFullTraversal(), "wrap requires traversal");

  auto ahead = UsnJournal::validateCheckpoint(state, {77U, 501});
  expect(!ahead && ahead.error().code == UsnJournalErrorCode::CheckpointAhead, "ahead detected");
  expect(ahead.error().requiresFullTraversal(), "ahead checkpoint requires traversal");
}

void testBoundedParsingAndCancellation()
{
  const auto buffer = makeReadBuffer(
    400,
    {makeV2Record(1U, 11U, 100, kFileCreate, u"one"),
     makeV2Record(2U, 11U, 200, kFileDelete, u"two"),
     makeV2Record(3U, 11U, 300, kDataOverwrite, u"three")});

  auto bounded = UsnJournal::parseReadBuffer(buffer, 12U, 2U);
  expect(bounded.has_value() && !bounded->complete, "record limit returns a partial page");
  expect(bounded->changes.size() == 2U && bounded->recordsConsumed == 2U, "limit is exact");
  expect(bounded->resumeUsn == 300, "resume starts at first unconsumed record");

  auto zero = UsnJournal::parseReadBuffer(buffer, 12U, 0U);
  expect(zero.has_value() && !zero->complete && zero->changes.empty(), "zero parser limit is safe");
  expect(zero->resumeUsn == 100, "zero limit still supplies a lossless resume USN");

  std::atomic_bool cancelled{true};
  auto stopped = UsnJournal::parseReadBuffer(buffer, 12U, 3U, &cancelled);
  expect(!stopped && stopped.error().code == UsnJournalErrorCode::Cancelled, "parser cancellation");
  expect(!stopped.error().requiresFullTraversal(), "cancellation is not a fallback decision");

  dedup::UsnReadOptions invalidOptions;
  invalidOptions.maxRecords = 0U;
  auto invalidRead = UsnJournal::readSince(std::filesystem::current_path(), {}, invalidOptions);
  expect(
    !invalidRead && invalidRead.error().code == UsnJournalErrorCode::InvalidArgument,
    "invalid limits rejected before native I/O");
}

void expectMalformed(const std::vector<std::byte>& buffer, const UsnJournalErrorCode code)
{
  auto parsed = UsnJournal::parseReadBuffer(buffer, 1U, 16U);
  expect(!parsed && parsed.error().code == code, "malformed buffer rejected with expected code");
  expect(parsed.error().requiresFullTraversal(), "native buffer corruption requires traversal");
}

void testMalformedAndFuzzLikeBuffers()
{
  expectMalformed({}, UsnJournalErrorCode::MalformedJournalData);
  expectMalformed(std::vector<std::byte>(7U), UsnJournalErrorCode::MalformedJournalData);

  const auto valid = makeReadBuffer(200, {makeV2Record(1U, 2U, 100, kFileCreate, u"valid")});

  auto truncatedHeader = valid;
  truncatedHeader.resize(12U);
  expectMalformed(truncatedHeader, UsnJournalErrorCode::MalformedJournalData);

  auto zeroLength = valid;
  writeScalar(zeroLength, 8U, std::uint32_t{0U});
  expectMalformed(zeroLength, UsnJournalErrorCode::MalformedJournalData);

  auto unalignedLength = valid;
  writeScalar(unalignedLength, 8U, std::uint32_t{79U});
  expectMalformed(unalignedLength, UsnJournalErrorCode::MalformedJournalData);

  auto unsupported = valid;
  writeScalar(unsupported, 12U, std::uint16_t{4U});
  expectMalformed(unsupported, UsnJournalErrorCode::UnsupportedRecordVersion);

  auto oddName = valid;
  writeScalar(oddName, 64U, std::uint16_t{3U});
  expectMalformed(oddName, UsnJournalErrorCode::MalformedJournalData);

  auto badNameOffset = valid;
  writeScalar(badNameOffset, 66U, std::uint16_t{2U});
  expectMalformed(badNameOffset, UsnJournalErrorCode::MalformedJournalData);

  auto nameOverrun = valid;
  writeScalar(nameOverrun, 64U, std::uint16_t{1000U});
  expectMalformed(nameOverrun, UsnJournalErrorCode::MalformedJournalData);

  auto truncatedRecord = valid;
  truncatedRecord.pop_back();
  expectMalformed(truncatedRecord, UsnJournalErrorCode::MalformedJournalData);

  auto nonAdvancingHeader = valid;
  writeScalar(nonAdvancingHeader, 0U, std::int64_t{100});
  expectMalformed(nonAdvancingHeader, UsnJournalErrorCode::MalformedJournalData);

  auto negativeHeader = valid;
  writeScalar(negativeHeader, 0U, std::int64_t{-1});
  expectMalformed(negativeHeader, UsnJournalErrorCode::MalformedJournalData);

  auto trailingGarbage = valid;
  trailingGarbage.push_back(std::byte{0x7f});
  expectMalformed(trailingGarbage, UsnJournalErrorCode::MalformedJournalData);

  std::uint64_t state = 0x9e3779b97f4a7c15ULL;
  const auto nextRandom = [&state]() {
    state ^= state << 7U;
    state ^= state >> 9U;
    state ^= state << 8U;
    return state;
  };

  for (std::size_t iteration = 0; iteration < 2000U; ++iteration)
  {
    const std::size_t size = static_cast<std::size_t>(nextRandom() % 512U);
    std::vector<std::byte> random(size);
    for (std::byte& byte : random)
      byte = static_cast<std::byte>(nextRandom() & 0xffU);
    auto parsed = UsnJournal::parseReadBuffer(random, 5U, 4U);
    if (parsed)
    {
      expect(parsed->changes.size() <= 4U, "random success remains record-bounded");
      expect(parsed->resumeUsn >= 0, "random success has a nonnegative resume USN");
    }
  }

  const auto seed = makeReadBuffer(
    300,
    {makeV2Record(1U, 2U, 100, kFileCreate, u"seed"),
     makeV3Record(sequentialId(3U), sequentialId(33U), 200, kDataOverwrite, u"seed3")});
  for (std::size_t iteration = 0; iteration < 1000U; ++iteration)
  {
    auto mutated = seed;
    const std::size_t flips = 1U + static_cast<std::size_t>(nextRandom() % 4U);
    for (std::size_t flip = 0; flip < flips; ++flip)
    {
      const std::size_t index = static_cast<std::size_t>(nextRandom() % mutated.size());
      mutated[index] ^= static_cast<std::byte>(1U << (nextRandom() % 8U));
    }
    auto parsed = UsnJournal::parseReadBuffer(mutated, 5U, 8U);
    if (parsed) expect(parsed->changes.size() <= 8U, "mutated success remains bounded");
  }
}

void testHardLinkAndReparsePointReasons()
{
  expect(
    UsnJournal::classifyReasons(kHardLinkChange) == UsnChangeKind::HardLinkChange,
    "hard-link change classified");
  expect(
    UsnJournal::classifyReasons(kReparsePointChange) == UsnChangeKind::ReparsePointChange,
    "reparse-point change classified");
  const UsnChangeKind combined =
    UsnJournal::classifyReasons(kHardLinkChange | kReparsePointChange | kFileCreate);
  expect(dedup::hasUsnChangeKind(combined, UsnChangeKind::Create), "combined create kept");
  expect(
    dedup::hasUsnChangeKind(combined, UsnChangeKind::HardLinkChange),
    "combined hard-link kept");
  expect(
    dedup::hasUsnChangeKind(combined, UsnChangeKind::ReparsePointChange),
    "combined reparse-point kept");
  expect(
    UsnJournal::classifyReasons(0x02000000U) == UsnChangeKind::None,
    "undefined reason bit remains None");

  constexpr dedup::VolumeSerial volume = 0x123456789ABCDEF0ULL;
  const auto buffer = makeReadBuffer(
    300,
    {makeV2Record(10U, 20U, 100, kHardLinkChange, u"linked.jpg"),
     makeV3Record(
       sequentialId(0x30U),
       sequentialId(0x40U),
       200,
       kReparsePointChange,
       u"reparse-dir")});
  auto parsed = UsnJournal::parseReadBuffer(buffer, volume, 8U);
  expect(parsed.has_value() && parsed->changes.size() == 2U, "hard-link/reparse buffer parses");
  expect(
    dedup::hasUsnChangeKind(parsed->changes[0].kinds, UsnChangeKind::HardLinkChange),
    "V2 hard-link record classified");
  expect(
    dedup::hasUsnChangeKind(parsed->changes[1].kinds, UsnChangeKind::ReparsePointChange),
    "V3 reparse-point record classified");
}

void testLiveCapabilityFallback()
{
  auto unc = UsnJournal::query(L"\\\\localhost\\C$\\");
  expect(!unc && unc.error().code == UsnJournalErrorCode::UncPath, "UNC rejected without I/O");
  expect(unc.error().requiresFullTraversal(), "UNC requires full traversal");

  auto live = UsnJournal::query(std::filesystem::current_path());
  if (live)
  {
    expect(live->nextUsn >= live->firstUsn, "live journal has ordered USNs");
    expect(live->maxSupportedMajorVersion >= 2U, "live journal supports known records");
  }
  else
  {
    expect(live.error().requiresFullTraversal(), "live capability failure requests traversal");
    expect(live.error().code != UsnJournalErrorCode::InvalidArgument, "live path was valid");
    expect(live.error().code != UsnJournalErrorCode::Cancelled, "live probe was not cancelled");
  }
}

using TestFunction = void (*)();

}  // namespace

int main()
{
  const std::array<std::pair<std::string_view, TestFunction>, 6U> tests{{
    {"mixed V2/V3 parsing", testParsesMixedV2V3AndReasons},
    {"hard-link and reparse-point reasons", testHardLinkAndReparsePointReasons},
    {"checkpoint fallback", testCheckpointFallbackDecisions},
    {"bounds and cancellation", testBoundedParsingAndCancellation},
    {"malformed fuzz-like buffers", testMalformedAndFuzzLikeBuffers},
    {"live capability fallback", testLiveCapabilityFallback},
  }};

  std::size_t passed = 0U;
  for (const auto& [name, function] : tests)
  {
    try
    {
      function();
      ++passed;
      std::cout << "[PASS] " << name << '\n';
    }
    catch (const std::exception& exception)
    {
      std::cerr << "[FAIL] " << name << ": " << exception.what() << '\n';
      return 1;
    }
  }

  std::cout << passed << " focused USN tests passed\n";
  return 0;
}
