#include "DirectoryDiscoveryStream.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonArray>
#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonParseError>
#include <QtCore/QtLogging>
#include <QtCore/QScopeGuard>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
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

struct CapturedQtMessage final
{
  QtMsgType type = QtDebugMsg;
  QString text;
};

// The stream target is intentionally a small standalone executable, so it
// cannot use QTest's message expectations.  Keep the equivalent capture
// local to this test process and forward messages to the handler that was
// installed by the caller.
class ScopedQtMessageCapture final
{
public:
  ScopedQtMessageCapture()
  {
    {
      const std::scoped_lock lock(s_mutex);
      if (s_active != nullptr)
      {
        throw TestFailure("nested Qt message capture is not supported");
      }
    }
    m_previous = qInstallMessageHandler(&ScopedQtMessageCapture::messageHandler);
    const std::scoped_lock lock(s_mutex);
    s_active = this;
  }

  ~ScopedQtMessageCapture()
  {
    {
      const std::scoped_lock lock(s_mutex);
      s_active = nullptr;
    }
    static_cast<void>(qInstallMessageHandler(m_previous));
  }

  ScopedQtMessageCapture(const ScopedQtMessageCapture&) = delete;
  ScopedQtMessageCapture& operator=(const ScopedQtMessageCapture&) = delete;

  [[nodiscard]] std::vector<CapturedQtMessage> messages() const
  {
    const std::scoped_lock lock(s_mutex);
    return m_messages;
  }

  [[nodiscard]] bool contains(const QString& text) const
  {
    const std::scoped_lock lock(s_mutex);
    for (const CapturedQtMessage& message : m_messages)
    {
      if (message.text.contains(text))
      {
        return true;
      }
    }
    return false;
  }

private:
  static void messageHandler(
    const QtMsgType type,
    const QMessageLogContext& context,
    const QString& message)
  {
    QtMessageHandler previous = nullptr;
    {
      const std::scoped_lock lock(s_mutex);
      if (s_active != nullptr)
      {
        try
        {
          s_active->m_messages.push_back(CapturedQtMessage{type, message});
        }
        catch (...)
        {
          // Logging must never turn a diagnostic assertion into a producer
          // failure when the test process is under memory pressure.
        }
        previous = s_active->m_previous;
      }
    }
    if (previous != nullptr)
    {
      previous(type, context, message);
    }
  }

  QtMessageHandler m_previous = nullptr;
  std::vector<CapturedQtMessage> m_messages;

  inline static std::mutex s_mutex;
  inline static ScopedQtMessageCapture* s_active = nullptr;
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
  return static_cast<std::uint64_t>(
    std::chrono::steady_clock::now().time_since_epoch().count());
}

#ifdef _WIN32

[[nodiscard]] std::filesystem::path extendedPath(const std::filesystem::path& input)
{
  std::wstring native = std::filesystem::absolute(input).native();
  for (wchar_t& character : native)
  {
    if (character == L'/')
    {
      character = L'\\';
    }
  }
  if (native.rfind(L"\\\\?\\", 0U) == 0U)
  {
    return std::filesystem::path(std::move(native));
  }
  if (native.rfind(L"\\\\", 0U) == 0U)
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
  {
  }

  ~ScopedHandle()
  {
    reset();
  }

  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;

  ScopedHandle(ScopedHandle&& other) noexcept
    : m_handle(std::exchange(other.m_handle, INVALID_HANDLE_VALUE))
  {
  }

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

private:
  void reset() noexcept
  {
    if (valid())
    {
      static_cast<void>(CloseHandle(m_handle));
      m_handle = INVALID_HANDLE_VALUE;
    }
  }

  HANDLE m_handle = INVALID_HANDLE_VALUE;
};

[[nodiscard]] ScopedHandle openDirectoryHandle(const std::filesystem::path& directory)
{
  return ScopedHandle(CreateFileW(
    extendedPath(directory).c_str(),
    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | FILE_TRAVERSE
      | SYNCHRONIZE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
    nullptr));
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

    for (std::uint32_t attempt = 0U; attempt < 100U; ++attempt)
    {
      m_path = base
        / ("DirectoryDiscoveryStreamTests-" + std::to_string(uniqueValue()) + '-'
           + std::to_string(attempt));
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

private:
  std::filesystem::path m_path;
};

void createDirectory(const std::filesystem::path& path)
{
#ifdef _WIN32
  if (CreateDirectoryW(extendedPath(path).c_str(), nullptr) == FALSE
      && GetLastError() != ERROR_ALREADY_EXISTS)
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
  const HANDLE handle = CreateFileW(
    extendedPath(path).c_str(),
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
  const bool succeeded = WriteFile(
                           handle,
                           contents.data(),
                           static_cast<DWORD>(contents.size()),
                           &written,
                           nullptr)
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

template<typename Predicate>
[[nodiscard]] bool waitUntil(Predicate&& predicate, const std::chrono::milliseconds timeout)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  return true;
}

#ifdef _WIN32

[[nodiscard]] dedup::NativeDirectoryWalker::AuthorizedSession beginSession(
  const std::filesystem::path& root,
  const ScopedHandle& rootHandle,
  std::atomic_int& leaseReleases,
  const dedup::NativeDirectoryWalkOptions& options = {})
{
  auto owner = std::shared_ptr<int>(new int(1), [&leaseReleases](int* value) {
    delete value;
    leaseReleases.fetch_add(1, std::memory_order_release);
  });
  auto lease = dedup::NativeDirectoryWalker::AuthorizedHandleLease::own(
    dedup::NativeDirectoryWalker::AuthorizedTraversalHandleLeaseCount,
    std::move(owner));
  auto result = dedup::NativeDirectoryWalker::beginAuthorizedRoot(
    reinterpret_cast<std::uintptr_t>(rootHandle.get()),
    extendedPath(root),
    std::move(lease),
    options);
  REQUIRE(result.has_value());
  return std::move(*result);
}

struct DrainResult final
{
  std::size_t entries = 0U;
  std::set<std::string> names;
  std::size_t terminalBatches = 0U;
  dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus terminalStatus =
    dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed;
};

[[nodiscard]] DrainResult drainToTerminal(dedup::DirectoryDiscoveryStream& stream)
{
  DrainResult result;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
  bool terminalSeen = false;
  while (!terminalSeen && std::chrono::steady_clock::now() < deadline)
  {
    // The terminal boundary is only consumed by the tryTake() that returns
    // it; FinishedWithoutBatch diagnostics rely on this distinction.
    REQUIRE(!stream.terminalConsumed());
    if (auto batch = stream.tryTake())
    {
      REQUIRE(batch->error.isEmpty());
      result.entries += batch->entries.size();
      for (const dedup::NativeDirectoryEntry& entry : batch->entries)
      {
        const std::filesystem::path name =
          entry.relativePath.empty() ? entry.path.filename() : entry.relativePath;
        REQUIRE(result.names.insert(name.generic_string()).second);
      }
      if (batch->advance.terminal())
      {
        ++result.terminalBatches;
        result.terminalStatus = batch->advance.status;
        terminalSeen = true;
      }
      continue;
    }
    static_cast<void>(stream.waitForData(std::chrono::milliseconds{20}));
  }
  REQUIRE(terminalSeen);
  REQUIRE(result.terminalBatches == 1U);
  REQUIRE(stream.terminalConsumed());
  REQUIRE(!stream.tryTake().has_value());
  REQUIRE(stream.terminalConsumed());
  return result;
}

[[nodiscard]] std::set<std::string> populateFlatRoot(
  const std::filesystem::path& root,
  const std::size_t count)
{
  createDirectory(root);
  std::set<std::string> expected;
  for (std::size_t index = 0U; index < count; ++index)
  {
    const std::string name = "entry-" + std::to_string(index) + ".jpg";
    writeFile(
      root / name,
      "DirectoryDiscoveryStream test entry " + std::to_string(index));
    expected.insert(name);
  }
  return expected;
}

void slowNativeQuantumDiagnosticIsBoundedAndPathFree()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "slow-quantum-scope";
  constexpr std::size_t kEntryCount = 513U;
  const std::set<std::string> expected = populateFlatRoot(root, kEntryCount);
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_bool delayInjected = false;
  std::atomic_int cancellationPolls = 0;
  std::atomic_int nonTerminalAdvances = 0;
  std::atomic_int leaseReleases = 0;
  ScopedQtMessageCapture messages;
  std::atomic_bool diagnosticSeenBeforeNonTerminalHook = false;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases),
      [&]() {
        const int poll = cancellationPolls.fetch_add(1, std::memory_order_acq_rel) + 1;
        // runProducer polls this observer twice before starting the native
        // timer: once in its loop condition and once immediately before
        // opening the quantum. Poll three is therefore the first observer
        // call inside AuthorizedSession::advance, which keeps the induced
        // delay inside the measured worker interval.
        if (poll == 3)
        {
          delayInjected.store(true, std::memory_order_release);
          std::this_thread::sleep_for(std::chrono::milliseconds{150});
        }
        return false;
      },
      {},
      4'096U,
      std::size_t{8U} * 1024U * 1024U,
      [&]() {
        nonTerminalAdvances.fetch_add(1, std::memory_order_acq_rel);
        diagnosticSeenBeforeNonTerminalHook.store(
          messages.contains(QStringLiteral("\"event\":\"native_discovery_quantum\"")),
          std::memory_order_release);
      });

    const DrainResult drained = drainToTerminal(stream);
    REQUIRE(drained.entries == kEntryCount);
    REQUIRE(drained.names == expected);
    REQUIRE(
      drained.terminalStatus
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
  }

  REQUIRE(delayInjected.load(std::memory_order_acquire));
  REQUIRE(cancellationPolls.load(std::memory_order_acquire) > 0);
  // 513 entries force a yielded first quantum, so the existing notification
  // seam proves that the diagnostic was emitted on the producer path before
  // the stream moved to its next non-terminal advance.  The callback receives
  // no path or other payload by construction.
  REQUIRE(nonTerminalAdvances.load(std::memory_order_acquire) > 0);
  REQUIRE(diagnosticSeenBeforeNonTerminalHook.load(std::memory_order_acquire));

  const QString lexicalRoot = QString::fromStdWString(root.wstring());
  std::size_t slowQuantumMessages = 0U;
  for (const CapturedQtMessage& captured : messages.messages())
  {
    if (captured.type != QtInfoMsg
        || !captured.text.contains(QStringLiteral("\"event\":\"native_discovery_quantum\"")))
    {
      continue;
    }
    ++slowQuantumMessages;
    REQUIRE(!captured.text.contains(lexicalRoot, Qt::CaseInsensitive));

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(captured.text.toUtf8(), &parseError);
    REQUIRE(parseError.error == QJsonParseError::NoError);
    REQUIRE(document.isObject());
    const QJsonObject object = document.object();
    REQUIRE(object.value(QStringLiteral("event")).toString() == "native_discovery_quantum");
    REQUIRE(object.value(QStringLiteral("duration_ms")).toDouble() >= 100.0);
    REQUIRE(object.value(QStringLiteral("duration_includes_backpressure")).toBool());
    REQUIRE(object.value(QStringLiteral("entries")).toDouble() > 0.0);
    REQUIRE(object.value(QStringLiteral("status")).toString() == "yielded");
    REQUIRE(object.value(QStringLiteral("buffered_entries")).toDouble() <= 4'096.0);
    for (const QString& key : object.keys())
    {
      REQUIRE(
        key == "event" || key == "duration_ms" || key == "duration_includes_backpressure"
        || key == "entries" || key == "status" || key == "buffered_entries");
    }
  }
  REQUIRE(slowQuantumMessages > 0U);
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void producerPublishesBeforeConsumerAndStopsAtBound()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  constexpr std::size_t kEntryCount = 6'000U;
  const std::set<std::string> expected = populateFlatRoot(root, kEntryCount);
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases),
      {},
      {},
      4'096U);

    REQUIRE(waitUntil(
      [&]() { return stream.publishedEntries() >= 4'096U; }, std::chrono::seconds{5}));
    REQUIRE(stream.publishedEntries() == 4'096U);
    REQUIRE(stream.bufferedEntries() == 4'096U);
    REQUIRE(!stream.finished());

    const DrainResult drained = drainToTerminal(stream);
    REQUIRE(drained.entries == kEntryCount);
    REQUIRE(drained.names == expected);
    REQUIRE(
      drained.terminalStatus
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
    REQUIRE(stream.publishedEntries() == kEntryCount);
    REQUIRE(stream.bufferedEntries() == 0U);
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void nonRecursiveAuthorizationOmitsNestedEntries()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  const std::filesystem::path nested = root / "nested";
  createDirectory(root);
  createDirectory(nested);
  writeFile(root / "root-entry.jpg", "root entry");
  writeFile(nested / "nested-entry.jpg", "nested entry must remain outside this stream");
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases),
      {},
      {},
      512U);
    const DrainResult drained = drainToTerminal(stream);
    // DirectoryDiscoveryStream owns only this authorized root quantum.  It
    // publishes the child directory as an item for a later lease, but must
    // not recursively publish that child's file in the same stream.
    REQUIRE(drained.entries == 2U);
    REQUIRE(drained.names.contains("root-entry.jpg"));
    REQUIRE(drained.names.contains("nested"));
    REQUIRE(!drained.names.contains("nested-entry.jpg"));
    REQUIRE(
      drained.terminalStatus
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void emptyRootKeepsTerminalBatchVisibleWithZeroEntries()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "empty-scope";
  createDirectory(root);
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases), {}, {}, 512U);
    REQUIRE(waitUntil(
      [&]() { return stream.hasQueuedBatches(); }, std::chrono::seconds{5}));
    REQUIRE(stream.bufferedEntries() == 0U);
    REQUIRE(waitUntil(
      [&]() { return stream.finished(); }, std::chrono::seconds{2}));
    // finished() with a queued terminal is the state a consumer must never
    // classify as FinishedWithoutBatch.
    REQUIRE(!stream.terminalConsumed());

    const std::optional<dedup::DirectoryDiscoveryStream::Batch> terminal = stream.tryTake();
    REQUIRE(terminal.has_value());
    REQUIRE(terminal->entries.isEmpty());
    REQUIRE(
      terminal->advance.status
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
    REQUIRE(stream.terminalConsumed());
    REQUIRE(!stream.hasQueuedBatches());
    REQUIRE(!stream.tryTake().has_value());
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void byteBoundAccountsForLongNativePaths()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "long-path-scope";
  createDirectory(root);
  constexpr std::size_t kEntryCount = 256U;
  std::set<std::string> expected;
  for (std::size_t index = 0U; index < kEntryCount; ++index)
  {
    const std::string name = std::string(200U, 'x') + '-' + std::to_string(index) + ".jpg";
    writeFile(root / name, "long path entry");
    expected.insert(name);
  }
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  constexpr std::size_t kMaximumBufferedBytes = 64U * 1024U;
  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases), {}, {}, 4'096U, kMaximumBufferedBytes);
    REQUIRE(waitUntil(
      [&]() { return stream.hasQueuedBatches(); }, std::chrono::seconds{5}));
    REQUIRE(stream.bufferedBytes() <= kMaximumBufferedBytes);

    const DrainResult drained = drainToTerminal(stream);
    REQUIRE(drained.entries == kEntryCount);
    REQUIRE(drained.names == expected);
    REQUIRE(stream.bufferedBytes() == 0U);
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void longTerminalErrorPathStillPublishesTypedTerminal()
{
  TemporaryDirectory temporary;
  // Use an extended-length root so this remains deterministic even when the
  // process is running with the legacy MAX_PATH compatibility setting.  The
  // forced directory-read failure below returns this whole path in the native
  // error, which is intentionally much larger than the 2 KiB stream budget.
  std::filesystem::path root = extendedPath(temporary.path() / "long-terminal-error-scope");
  createDirectory(root);
  for (std::size_t index = 0U; index < 16U; ++index)
  {
    root /= std::wstring(180U, L'x') + std::to_wstring(index);
    createDirectory(root);
  }
  REQUIRE(root.native().size() > 2'048U);

  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  dedup::NativeDirectoryWalkOptions options;
  options.extendedDirectoryErrorOverrideForTesting = ERROR_ACCESS_DENIED;
  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases, options), {}, {}, 512U, 2'048U);
    REQUIRE(stream.waitForData(std::chrono::seconds{5}));
    REQUIRE(waitUntil([&]() { return stream.finished(); }, std::chrono::seconds{2}));

    const std::optional<dedup::DirectoryDiscoveryStream::Batch> terminal = stream.tryTake();
    REQUIRE(terminal.has_value());
    REQUIRE(terminal->entries.isEmpty());
    REQUIRE(
      terminal->advance.status
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed);
    REQUIRE(terminal->advance.error.has_value());
    REQUIRE(
      terminal->advance.error->operation
      == dedup::NativeDirectoryWalkOperation::ReadDirectory);
    REQUIRE(terminal->advance.error->errorCode.value() == ERROR_ACCESS_DENIED);
    REQUIRE(terminal->advance.error->path.empty());
    REQUIRE(terminal->error.isEmpty());
    REQUIRE(stream.bufferedBytes() == 0U);
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void pauseFreezesProducerAndResumeCompletesExactSet()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  constexpr std::size_t kEntryCount = 4'000U;
  const std::set<std::string> expected = populateFlatRoot(root, kEntryCount);
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_bool paused = false;
  std::atomic_int pausePolls = 0;
  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases),
      {},
      [&]() {
        if (!paused.load(std::memory_order_acquire))
        {
          return false;
        }
        pausePolls.fetch_add(1, std::memory_order_acq_rel);
        return true;
      },
      512U);

    REQUIRE(waitUntil(
      [&]() { return stream.publishedEntries() >= 512U; }, std::chrono::seconds{5}));
    paused.store(true, std::memory_order_release);
    // Free exactly one bounded batch after requesting pause.  A producer that
    // is waiting for queue capacity must still poll the pause boundary before
    // opening another native quantum.
    const std::optional<dedup::DirectoryDiscoveryStream::Batch> firstBatch = stream.tryTake();
    REQUIRE(firstBatch.has_value());
    REQUIRE(!firstBatch->advance.terminal());
    REQUIRE(waitUntil(
      [&]() { return pausePolls.load(std::memory_order_acquire) > 0; },
      std::chrono::seconds{5}));
    std::set<std::string> firstNames;
    for (const dedup::NativeDirectoryEntry& entry : firstBatch->entries)
    {
      const std::filesystem::path name =
        entry.relativePath.empty() ? entry.path.filename() : entry.relativePath;
      REQUIRE(firstNames.insert(name.generic_string()).second);
    }
    const std::size_t publishedWhilePaused = stream.publishedEntries();
    REQUIRE(publishedWhilePaused == static_cast<std::size_t>(firstBatch->entries.size()));
    REQUIRE(stream.bufferedEntries() == 0U);
    REQUIRE(!stream.waitForData(std::chrono::milliseconds{200}));
    REQUIRE(stream.publishedEntries() == publishedWhilePaused);
    REQUIRE(!stream.finished());

    paused.store(false, std::memory_order_release);
    const DrainResult drained = drainToTerminal(stream);
    REQUIRE(drained.entries + firstBatch->entries.size() == kEntryCount);
    for (const std::string& name : drained.names)
    {
      REQUIRE(firstNames.insert(name).second);
    }
    REQUIRE(firstNames == expected);
    REQUIRE(
      drained.terminalStatus
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void pauseArrivingDuringNativeEntryDrainsQuantumWithoutDeadlock()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  constexpr std::size_t kEntryCount = 2'048U;
  const std::set<std::string> expected = populateFlatRoot(root, kEntryCount);
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  // The first two pause polls happen before the native quantum starts.  Arm
  // the pause on the first onEntry poll so the producer is tested while
  // AuthorizedSession::advance is still executing, rather than only at the
  // inter-quantum boundary covered by pauseFreezesProducer... above.
  std::atomic_int pausePolls = 0;
  std::atomic_bool pauseTriggered = false;
  std::atomic_bool releasePause = false;
  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases),
      {},
      [&]() {
        const int poll = pausePolls.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (poll >= 3)
        {
          pauseTriggered.store(true, std::memory_order_release);
        }
        return pauseTriggered.load(std::memory_order_acquire)
          && !releasePause.load(std::memory_order_acquire);
      },
      512U);

    REQUIRE(waitUntil(
      [&]() { return pauseTriggered.load(std::memory_order_acquire); },
      std::chrono::seconds{5}));

    // A pause observed from onEntry must let the current bounded native
    // quantum publish its replayable prefix and then stop.  The old blocking
    // waitForPause implementation remained inside onEntry here, so this
    // assertion timed out with zero published entries until Resume arrived.
    REQUIRE(waitUntil(
      [&]() { return stream.publishedEntries() > 0U; }, std::chrono::seconds{2}));
    const std::size_t publishedWhilePaused = stream.publishedEntries();
    REQUIRE(!stream.finished());
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    REQUIRE(stream.publishedEntries() == publishedWhilePaused);
    REQUIRE(!stream.finished());

    releasePause.store(true, std::memory_order_release);
    const DrainResult drained = drainToTerminal(stream);
    REQUIRE(drained.entries == kEntryCount);
    REQUIRE(drained.names == expected);
    REQUIRE(
      drained.terminalStatus
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void operationPauseRetainsDeliveredEntryUntilResume()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "parked-entry";
  const std::set<std::string> expected = populateFlatRoot(root, 1'024U);
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());
  auto pauseGate = std::make_shared<std::atomic_bool>(false);
  std::atomic_int pausePolls = 0;
  std::atomic_bool pauseArmed = true;
  std::atomic_bool pauseTriggered = false;
  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases), {},
      [&]() {
        if (pausePolls.fetch_add(1, std::memory_order_acq_rel) >= 2
            && pauseArmed.exchange(false, std::memory_order_acq_rel))
        {
          // As in the callback-pause regression, poll three occurs after
          // delivering an entry. The operation gate must retain that entry
          // rather than publish it after its pause acknowledgement.
          pauseGate->store(true, std::memory_order_release);
          pauseTriggered.store(true, std::memory_order_release);
          return true;
        }
        return false;
      },
      512U, std::size_t{8U} * 1024U * 1024U, {}, pauseGate);
    REQUIRE(waitUntil(
      [&]() { return pauseTriggered.load(std::memory_order_acquire)
        && stream.pauseBoundaryQuiescent(); }, std::chrono::seconds{2}));
    const std::size_t pausedPublished = stream.publishedEntries();
    REQUIRE(pausedPublished == 0U);
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    REQUIRE(stream.publishedEntries() == pausedPublished);
    REQUIRE(!stream.finished());
    pauseGate->store(false, std::memory_order_release);
    stream.wakeForResume();
    const DrainResult drained = drainToTerminal(stream);
    REQUIRE(drained.terminalStatus
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
    REQUIRE(drained.names == expected);
    REQUIRE(drained.entries == expected.size());
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void operationPauseUnderBytePressurePreservesCurrentEntry()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "byte-pressure-pause";
  const std::set<std::string> expected = populateFlatRoot(root, 1'024U);
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());
  auto pauseGate = std::make_shared<std::atomic_bool>(false);
  auto activity = std::make_shared<std::atomic_int>(0);
  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases), {}, {},
      512U, 8'192U, {}, pauseGate, activity);
    // With no consumer and a small byte budget the producer must park inside
    // onEntry after publishing its earlier prefix, not at the entry-count
    // quantum limit. That current native entry still needs delivery.
    REQUIRE(waitUntil([&]() {
      return stream.publishedEntries() > 0U
        && activity->load(std::memory_order_acquire) == 1;
    }, std::chrono::seconds{5}));
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    REQUIRE(!stream.finished());
    REQUIRE(stream.publishedEntries() < 512U);
    pauseGate->store(true, std::memory_order_release);
    REQUIRE(waitUntil(
      [&]() { return stream.pauseBoundaryQuiescent(); }, std::chrono::seconds{2}));
    const std::size_t pausedPublished = stream.publishedEntries();
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    REQUIRE(stream.publishedEntries() == pausedPublished);
    REQUIRE(!stream.finished());
    pauseGate->store(false, std::memory_order_release);
    stream.wakeForResume();
    const DrainResult drained = drainToTerminal(stream);
    REQUIRE(drained.terminalStatus
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
    REQUIRE(drained.names == expected);
    REQUIRE(drained.entries == expected.size());
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void operationPauseWaitsForNativeBoundaryAndRetainsPrefix()
{
  for (const bool cancelWhilePaused : {false, true})
  {
    TemporaryDirectory temporary;
    const std::filesystem::path root = temporary.path() / "operation-pause";
    constexpr std::size_t kEntryCount = 1'024U;
    const std::set<std::string> expected = populateFlatRoot(root, kEntryCount);
    ScopedHandle rootHandle = openDirectoryHandle(root);
    REQUIRE(rootHandle.valid());

    auto pauseGate = std::make_shared<std::atomic_bool>(false);
    auto activity = std::make_shared<std::atomic_int>(0);
    std::atomic_int cancellationPolls = 0;
    std::atomic_bool nativeObserverEntered = false;
    std::atomic_bool releaseNativeObserver = false;
    std::atomic_int leaseReleases = 0;
    {
      dedup::DirectoryDiscoveryStream stream(
        beginSession(root, rootHandle, leaseReleases),
        [&]() {
          // The first two cancellation polls precede advance(); the third
          // is inside its native quantum, as in the diagnostic regression.
          if (cancellationPolls.fetch_add(1, std::memory_order_acq_rel) == 2)
          {
            nativeObserverEntered.store(true, std::memory_order_release);
            while (!releaseNativeObserver.load(std::memory_order_acquire))
            {
              std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
          }
          return false;
        },
        {}, 512U, std::size_t{8U} * 1024U * 1024U, {}, pauseGate, activity);
      // Release the held callback before stream destruction on every failed
      // assertion; otherwise a regression would strand a worker in this test.
      const auto releaseOnExit = qScopeGuard([&]() {
        releaseNativeObserver.store(true, std::memory_order_release);
        pauseGate->store(false, std::memory_order_release);
        stream.requestStop();
      });
      REQUIRE(waitUntil(
        [&]() { return nativeObserverEntered.load(std::memory_order_acquire); },
        std::chrono::seconds{5}));
      REQUIRE(activity->load(std::memory_order_acquire) == 1);
      pauseGate->store(true, std::memory_order_release);
      REQUIRE(!stream.pauseBoundaryQuiescent());
      releaseNativeObserver.store(true, std::memory_order_release);
      REQUIRE(waitUntil(
        [&]() { return stream.pauseBoundaryQuiescent(); }, std::chrono::seconds{2}));
      const std::size_t pausedPublished = stream.publishedEntries();
      std::this_thread::sleep_for(std::chrono::milliseconds{200});
      REQUIRE(stream.publishedEntries() == pausedPublished);
      REQUIRE(!stream.finished());

      if (cancelWhilePaused)
      {
        stream.requestStop();
      }
      else
      {
        pauseGate->store(false, std::memory_order_release);
        stream.wakeForResume();
      }
      const DrainResult drained = drainToTerminal(stream);
      if (cancelWhilePaused)
      {
        REQUIRE(drained.terminalStatus
          == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Cancelled);
      }
      else
      {
        REQUIRE(drained.terminalStatus
          == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Completed);
        REQUIRE(drained.entries == kEntryCount);
        REQUIRE(drained.names == expected);
      }
    }
    REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
  }
}

void cancellationDrainsOnceAndReleasesAuthorizedLease()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  constexpr std::size_t kEntryCount = 6'000U;
  const std::set<std::string> expected = populateFlatRoot(root, kEntryCount);
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases),
      {},
      {},
      512U);
    REQUIRE(waitUntil(
      [&]() { return stream.publishedEntries() == 512U; }, std::chrono::seconds{5}));
    REQUIRE(stream.bufferedEntries() == 512U);
    // Stop while the bounded queue is full. The producer must publish a
    // deferred cancellation marker without waiting for a consumer, release
    // its authorized session, and become finished before the queue is
    // drained.
    stream.requestStop();
    REQUIRE(waitUntil([&]() { return stream.finished(); }, std::chrono::seconds{2}));
    REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
    REQUIRE(stream.bufferedEntries() == 512U);

    const DrainResult drained = drainToTerminal(stream);
    REQUIRE(drained.entries == 512U);
    for (const std::string& name : drained.names)
    {
      REQUIRE(expected.contains(name));
    }
    REQUIRE(
      drained.terminalStatus
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Cancelled);
    REQUIRE(waitUntil(
      [&]() { return stream.finished(); }, std::chrono::seconds{2}));
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void externalCancellationWhileQueueFullStopsAndDrains()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  constexpr std::size_t kEntryCount = 4'000U;
  const std::set<std::string> expected = populateFlatRoot(root, kEntryCount);
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_bool cancelled = false;
  std::atomic_bool cancellationObserved = false;
  std::atomic_int cancellationPolls = 0;
  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases),
      [&]() {
        cancellationPolls.fetch_add(1, std::memory_order_acq_rel);
        if (cancelled.load(std::memory_order_acquire))
        {
          cancellationObserved.store(true, std::memory_order_release);
          return true;
        }
        return false;
      },
      {},
      512U);
    REQUIRE(waitUntil(
      [&]() { return stream.publishedEntries() == 512U; }, std::chrono::seconds{5}));
    REQUIRE(stream.bufferedEntries() == 512U);

    // Do not call requestStop(): this exercises the coordinator-owned
    // cancellation callback while the producer is blocked by a full queue.
    cancelled.store(true, std::memory_order_release);
    REQUIRE(waitUntil(
      [&]() { return cancellationObserved.load(std::memory_order_acquire); },
      std::chrono::seconds{5}));
    REQUIRE(cancellationPolls.load(std::memory_order_acquire) > 0);
    REQUIRE(stream.bufferedEntries() == 512U);
    REQUIRE(waitUntil([&]() { return stream.finished(); }, std::chrono::seconds{2}));
    REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
    REQUIRE(stream.bufferedEntries() == 512U);

    const std::optional<dedup::DirectoryDiscoveryStream::Batch> firstBatch = stream.tryTake();
    REQUIRE(firstBatch.has_value());
    REQUIRE(!firstBatch->advance.terminal());
    REQUIRE(firstBatch->entries.size() == 512U);
    const DrainResult drained = drainToTerminal(stream);
    REQUIRE(drained.entries + firstBatch->entries.size() == 512U);
    for (const std::string& name : drained.names)
    {
      REQUIRE(expected.contains(name));
    }
    REQUIRE(
      drained.terminalStatus
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Cancelled);
    REQUIRE(waitUntil(
      [&]() { return stream.finished(); }, std::chrono::seconds{2}));
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void producerFailureWhileQueueFullPublishesDeferredFailedTerminal()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  static_cast<void>(populateFlatRoot(root, 6'000U));
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_bool failureHookEntered = false;
  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases),
      {},
      {},
      512U,
      std::size_t{8U} * 1024U * 1024U,
      [&]() {
        // The first non-terminal quantum fills this one-batch queue. Throw
        // only after that publication so the failed terminal publication is
        // forced to take the deferred scalar path when cancellation races it.
        failureHookEntered.store(true, std::memory_order_release);
        throw std::runtime_error("forced producer failure");
      });

    REQUIRE(waitUntil(
      [&]() { return stream.publishedEntries() == 512U; }, std::chrono::seconds{5}));
    REQUIRE(waitUntil(
      [&]() { return failureHookEntered.load(std::memory_order_acquire); },
      std::chrono::seconds{2}));
    const std::size_t fullQueueBytes = stream.bufferedBytes();
    REQUIRE(fullQueueBytes > 0U);
    stream.requestStop();
    REQUIRE(waitUntil([&]() { return stream.finished(); }, std::chrono::seconds{2}));
    REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
    REQUIRE(stream.bufferedEntries() == 512U);
    REQUIRE(stream.bufferedBytes() == fullQueueBytes);

    const std::optional<dedup::DirectoryDiscoveryStream::Batch> data = stream.tryTake();
    REQUIRE(data.has_value());
    REQUIRE(data->entries.size() == 512U);
    REQUIRE(!data->advance.terminal());

    const std::optional<dedup::DirectoryDiscoveryStream::Batch> failure = stream.tryTake();
    REQUIRE(failure.has_value());
    REQUIRE(failure->entries.isEmpty());
    REQUIRE(
      failure->advance.status
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Failed);
    REQUIRE(failure->error == QStringLiteral("Authorized directory stream failed."));
    REQUIRE(!stream.hasQueuedBatches());
    REQUIRE(!stream.tryTake().has_value());
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void deferredTerminalStatusSurvivesThrowingCancellationObserver()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  static_cast<void>(populateFlatRoot(root, 6'000U));
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_bool triggerCancellation = false;
  std::atomic_bool throwOnce = true;
  std::atomic_int leaseReleases = 0;
  std::atomic_int cancellationPolls = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases),
      [&]() {
        cancellationPolls.fetch_add(1, std::memory_order_acq_rel);
        if (!triggerCancellation.load(std::memory_order_acquire))
        {
          return false;
        }
        if (throwOnce.exchange(false, std::memory_order_acq_rel))
        {
          throw std::runtime_error("forced cancellation observer failure");
        }
        return true;
      },
      {},
      512U);

    REQUIRE(waitUntil(
      [&]() { return stream.publishedEntries() == 512U; }, std::chrono::seconds{5}));
    const std::size_t fullQueueBytes = stream.bufferedBytes();
    REQUIRE(fullQueueBytes > 0U);
    triggerCancellation.store(true, std::memory_order_release);
    REQUIRE(waitUntil(
      [&]() { return cancellationPolls.load(std::memory_order_acquire) >= 2; },
      std::chrono::seconds{2}));
    REQUIRE(waitUntil([&]() { return stream.finished(); }, std::chrono::seconds{2}));
    REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
    REQUIRE(!throwOnce.load(std::memory_order_acquire));
    REQUIRE(stream.bufferedEntries() == 512U);
    REQUIRE(stream.bufferedBytes() == fullQueueBytes);

    const std::optional<dedup::DirectoryDiscoveryStream::Batch> data = stream.tryTake();
    REQUIRE(data.has_value());
    REQUIRE(data->entries.size() == 512U);
    REQUIRE(!data->advance.terminal());

    const std::optional<dedup::DirectoryDiscoveryStream::Batch> failure = stream.tryTake();
    REQUIRE(failure.has_value());
    REQUIRE(failure->entries.isEmpty());
    REQUIRE(
      failure->advance.status
      == dedup::NativeDirectoryWalker::AuthorizedAdvanceStatus::Cancelled);
    REQUIRE(failure->error.isEmpty());
    REQUIRE(!stream.hasQueuedBatches());
    REQUIRE(!stream.tryTake().has_value());
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

void destructionWithFullQueueReleasesAuthorizedLease()
{
  TemporaryDirectory temporary;
  const std::filesystem::path root = temporary.path() / "scope";
  static_cast<void>(populateFlatRoot(root, 6'000U));
  ScopedHandle rootHandle = openDirectoryHandle(root);
  REQUIRE(rootHandle.valid());

  std::atomic_int leaseReleases = 0;
  {
    dedup::DirectoryDiscoveryStream stream(
      beginSession(root, rootHandle, leaseReleases),
      {},
      {},
      4'096U);
    REQUIRE(waitUntil(
      [&]() { return stream.publishedEntries() == 4'096U; }, std::chrono::seconds{5}));
    REQUIRE(!stream.finished());
    // The destructor must wake a producer blocked by a full bounded queue and
    // join it before the authorized session/lease goes out of scope.
    stream.requestStop();
  }
  REQUIRE(leaseReleases.load(std::memory_order_acquire) == 1);
}

#else

void slowNativeQuantumDiagnosticIsBoundedAndPathFree()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void producerPublishesBeforeConsumerAndStopsAtBound()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void nonRecursiveAuthorizationOmitsNestedEntries()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void emptyRootKeepsTerminalBatchVisibleWithZeroEntries()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void byteBoundAccountsForLongNativePaths()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void longTerminalErrorPathStillPublishesTypedTerminal()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void pauseFreezesProducerAndResumeCompletesExactSet()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void pauseArrivingDuringNativeEntryDrainsQuantumWithoutDeadlock()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void operationPauseWaitsForNativeBoundaryAndRetainsPrefix()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void operationPauseRetainsDeliveredEntryUntilResume()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void operationPauseUnderBytePressurePreservesCurrentEntry()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void cancellationDrainsOnceAndReleasesAuthorizedLease()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void externalCancellationWhileQueueFullStopsAndDrains()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

void destructionWithFullQueueReleasesAuthorizedLease()
{
  throw TestSkipped("Directory discovery stream is Windows-only.");
}

#endif

// The test executable itself supplies a disposable child process. It never
// opens the anchor or source paths: only the inherited policy mapping and pipe.
int runCloudFixture(const QStringList& arguments)
{
#ifdef _WIN32
  const auto value = [&](const QString& key) {
    const auto index = arguments.indexOf(key);
    return index >= 0 && index + 1 < arguments.size() ? arguments.at(index + 1).toULongLong() : 0;
  };
  const auto size = value(QStringLiteral("--request-bytes"));
  const auto handle = reinterpret_cast<HANDLE>(value(QStringLiteral("--request-handle")));
  if (size == 0 || size > dedup::CloudFileMaxRequestBytes) return 2;
  const auto* view = MapViewOfFile(handle, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(size));
  if (!view) return 2;
  const auto object = QJsonDocument::fromJson(QByteArray(static_cast<const char*>(view), static_cast<qsizetype>(size))).object();
  UnmapViewOfFile(view);
  const auto request = dedup::cloudRequestFromJson(object);
  if (!request) return 2;
  const auto send = [&](QJsonObject frame, bool stale = false) {
    frame.insert("attempt", stale ? QStringLiteral("expired-attempt") : request->attemptToken);
    QByteArray bytes = QJsonDocument(frame).toJson(QJsonDocument::Compact); bytes.append('\n');
    DWORD written = 0;
    return WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), bytes.constData(), static_cast<DWORD>(bytes.size()), &written, nullptr)
      && written == static_cast<DWORD>(bytes.size());
  };
  const auto progress = [&](int entries) {
    return send({{"type", "progress"}, {"disk", "0"}, {"validated", "0"}, {"hashed", "0"},
      {"entries", QString::number(entries)}});
  };
  if (request->attemptToken == QLatin1String("fixture-heartbeat")
      || request->attemptToken == QLatin1String("fixture-ignore-cancel"))
  {
    for (;;) { if (!progress(0)) return 3; Sleep(40); }
  }
  if (request->attemptToken == QLatin1String("fixture-progress"))
    for (int i = 1; i <= 10; ++i) { if (!progress(i)) return 3; Sleep(100); }
  if (request->attemptToken == QLatin1String("fixture-stream"))
  {
    QJsonArray entries;
    for (int i = 0; i < 8; ++i)
    {
      dedup::NativeDirectoryEntry entry;
      entry.name = std::filesystem::path("fixture-" + std::to_string(i) + ".jpg");
      entry.relativePath = entry.name; entry.path = entry.name;
      entries.append(dedup::cloudEntryToJson(entry));
    }
    if (!progress(8) || !send({{"type", "entries"}, {"values", entries}})) return 3;
  }
  if (request->attemptToken == QLatin1String("fixture-stale"))
  { if (!progress(1)) return 3; Sleep(100); }
  dedup::CloudFileWorkerResult result;
  result.status = dedup::CloudFileStatus::Completed; result.identity = request->expectedIdentity;
  if (request->attemptToken == QLatin1String("fixture-missing"))
    result.status = dedup::CloudFileStatus::ConfirmedMissing;
  if (request->attemptToken == QLatin1String("fixture-replaced"))
    result.status = dedup::CloudFileStatus::ConfirmedIdentityChange;
  if (request->attemptToken == QLatin1String("fixture-progress"))
  {
    result.hasTimestamps = true;
    result.createdMs = 1'600'000'000'123LL;
    result.modifiedMs = 1'700'000'000'456LL;
    result.accessedMs = 1'800'000'000'789LL;
  }
  return send({{"type", "result"}, {"value", dedup::cloudResultToJson(result)}},
    request->attemptToken == QLatin1String("fixture-stale")) ? 0 : 3;
#else
  static_cast<void>(arguments); return 2;
#endif
}

void cloudWorkerIsolationAndPolicyBoundaries()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  auto root = dedup::inspectPhysicalDirectoryForTraversal(temporary.path());
  REQUIRE(root.has_value());
  dedup::CloudFileWorkerRequest request;
  request.operation = dedup::CloudFileOperation::EnumerateDirectory;
  request.expectedIdentity = root->identity;
  request.attemptToken = QStringLiteral("fixture-heartbeat");
  dedup::CloudFileWorkerClient::Options options;
  options.helperPath = QCoreApplication::applicationFilePath();
  options.noProgressTimeoutMs = 500;
  options.cancellationGraceMs = 25;
  dedup::CloudFileWorkerClient client(options);
  QElapsedTimer elapsed; elapsed.start();
  std::size_t heartbeats = 0;
  auto result = client.run(*root, request, nullptr, [&](const auto&) { ++heartbeats; });
  REQUIRE(heartbeats > 1);
  REQUIRE(result.status == dedup::CloudFileStatus::DeferredNoProgress);
  REQUIRE(elapsed.elapsed() < 3000);

  request.attemptToken = QStringLiteral("fixture-progress");
  elapsed.restart();
  result = client.run(*root, request);
  REQUIRE(result.completed());
  REQUIRE(result.hasTimestamps);
  REQUIRE(result.createdMs == 1'600'000'000'123LL);
  REQUIRE(result.modifiedMs == 1'700'000'000'456LL);
  REQUIRE(result.accessedMs == 1'800'000'000'789LL);
  REQUIRE(elapsed.elapsed() >= options.noProgressTimeoutMs);

  request.attemptToken = QStringLiteral("fixture-ignore-cancel");
  elapsed.restart();
  result = client.run(*root, request, nullptr, {}, {}, [&] { return elapsed.elapsed() >= 200; });
  REQUIRE(result.status == dedup::CloudFileStatus::Cancelled);
  REQUIRE(elapsed.elapsed() < 3000);

  request.attemptToken = QStringLiteral("fixture-stale");
  result = client.run(*root, request);
  REQUIRE(result.status == dedup::CloudFileStatus::DeferredProvider);
  REQUIRE(!result.invalidatesExpectedIdentity());
  request.attemptToken = QStringLiteral("fixture-missing");
  result = client.run(*root, request);
  REQUIRE(result.status == dedup::CloudFileStatus::ConfirmedMissing);
  REQUIRE(result.invalidatesExpectedIdentity());
  request.attemptToken = QStringLiteral("fixture-replaced");
  result = client.run(*root, request);
  REQUIRE(result.status == dedup::CloudFileStatus::ConfirmedIdentityChange);
  REQUIRE(result.invalidatesExpectedIdentity());

  // Both confirmed outcomes must survive the streamed terminal boundary so
  // discovery can request fresh coverage instead of retrying the old identity.
  for (const bool missing : {true, false})
  {
    request.attemptToken = missing ? QStringLiteral("fixture-missing") : QStringLiteral("fixture-replaced");
    dedup::DirectoryDiscoveryStream stream(*root, request, {}, {}, 2, 64 * 1024, {}, {}, {}, options);
    REQUIRE(waitUntil([&] { return stream.finished(); }, std::chrono::seconds{3}));
    const auto terminal = stream.tryTake();
    REQUIRE(terminal.has_value());
    REQUIRE(terminal->advance.terminal());
    REQUIRE(terminal->cloudStatus == (missing ? dedup::CloudFileStatus::ConfirmedMissing
                                            : dedup::CloudFileStatus::ConfirmedIdentityChange));
    REQUIRE(!stream.tryTake().has_value());
  }

  request.attemptToken = QStringLiteral("fixture-stream");
  {
    dedup::DirectoryDiscoveryStream stream(*root, request, {}, {}, 2, 64 * 1024, {}, {}, {}, options);
    REQUIRE(waitUntil([&] { return stream.publishedEntries() == 2; }, std::chrono::seconds{3}));
    REQUIRE(stream.bufferedEntries() == 2);
    REQUIRE(stream.bufferedBytes() <= 64 * 1024);
    stream.requestStop();
    REQUIRE(waitUntil([&] { return stream.finished(); }, std::chrono::seconds{2}));
    unsigned entries = 0, terminals = 0;
    while (auto batch = stream.tryTake())
    {
      entries += static_cast<unsigned>(batch->entries.size());
      if (batch->cloudStatus)
      { ++terminals; REQUIRE(*batch->cloudStatus == dedup::CloudFileStatus::Cancelled); }
    }
    REQUIRE(entries == 2);
    REQUIRE(terminals == 1);
  }

  // Invalid media requests fail before checking the deliberately missing helper,
  // proving that no source/content request can reach the process boundary.
  options.helperPath = QString::fromStdWString((temporary.path() / "absent-worker.exe").wstring());
  dedup::CloudFileWorkerClient neverLaunched(options);
  request.operation = dedup::CloudFileOperation::HydrateAndHashMedia;
  request.expectedParentIdentity = root->identity;
  request.expectedIdentity.attributes = 0;
  request.relativePath = QStringLiteral("document.txt");
  request.allowedMediaExtensions = {QStringLiteral("txt")};
  REQUIRE(neverLaunched.run(*root, request).status == dedup::CloudFileStatus::InvalidRequest);
  request.relativePath = QStringLiteral("video.mp4");
  request.allowedMediaExtensions = {QStringLiteral("jpg")};
  REQUIRE(neverLaunched.run(*root, request).status == dedup::CloudFileStatus::InvalidRequest);
  request.relativePath = QStringLiteral("excluded/photo.jpg");
  request.excludedRelativePaths = {QStringLiteral("excluded")};
  REQUIRE(neverLaunched.run(*root, request).status == dedup::CloudFileStatus::InvalidRequest);
  request.excludedRelativePaths.clear();
  request.relativePath = QStringLiteral("../photo.jpg");
  REQUIRE(neverLaunched.run(*root, request).status == dedup::CloudFileStatus::InvalidRequest);
  request.relativePath = QStringLiteral("photo.jpg");
  request.expectedIdentity.attributes = FILE_ATTRIBUTE_REPARSE_POINT;
  request.expectedIdentity.reparseTag = IO_REPARSE_TAG_SYMLINK;
  REQUIRE(neverLaunched.run(*root, request).status == dedup::CloudFileStatus::InvalidRequest);
  request.expectedIdentity.reparseTag = 0x9000001AU;
  REQUIRE(dedup::validateCloudFileRequest(request));
  request.expectedParentIdentity.reset();
  REQUIRE(neverLaunched.run(*root, request).status == dedup::CloudFileStatus::InvalidRequest);
  for (const auto& extension : QStringLiteral("jpg jpeg png bmp gif tif tiff webp heic heif avif mp4 mov mkv avi wmv flv webm m4v ts mpeg mpg").split(' '))
    REQUIRE(dedup::cloudMediaExtensionSupported(QStringView(extension)));
#else
  throw TestSkipped("Cloud worker isolation is Windows-only.");
#endif
}

void cloudWorkerThrottlesDirectoryProgressFramesToBatchBoundaries()
{
#ifdef _WIN32
  TemporaryDirectory temporary;
  constexpr std::size_t FileCount = 300;
  for (std::size_t index = 0; index < FileCount; ++index)
  {
    std::ofstream file(temporary.path() / ("item-" + std::to_string(index) + ".jpg"), std::ios::binary);
    REQUIRE(file.good());
  }
  auto root = dedup::inspectPhysicalDirectoryForTraversal(temporary.path());
  REQUIRE(root.has_value());

  dedup::CloudFileWorkerRequest request;
  request.operation = dedup::CloudFileOperation::EnumerateDirectory;
  request.expectedIdentity = root->identity;
  request.attemptToken = QStringLiteral("real-worker-progress-throttle");

  std::size_t progressFrames = 0;
  quint64 maxReportedEntries = 0;
  std::size_t deliveredEntries = 0;
  dedup::CloudFileWorkerClient client;
  const auto result = client.run(
    *root,
    request,
    nullptr,
    [&](const dedup::CloudFileProgress& progress) {
      ++progressFrames;
      if (progress.directoryEntries > maxReportedEntries)
      {
        maxReportedEntries = progress.directoryEntries;
      }
    },
    [&](const QVector<dedup::NativeDirectoryEntry>& batch) {
      deliveredEntries += static_cast<std::size_t>(batch.size());
      return true;
    });
  REQUIRE(result.completed());
  REQUIRE(deliveredEntries == FileCount);
  REQUIRE(maxReportedEntries == FileCount);
  // Batched throttling emits ~ceil(300/128) = 3 frames (or time-gated frames on slow hosts),
  // never one JSON IPC frame per individual entry.
  REQUIRE(progressFrames >= 1U);
  REQUIRE(progressFrames < 64U);
#else
  throw TestSkipped("Cloud worker progress throttling is Windows-only.");
#endif
}

}  // namespace

int main(int argc, char** argv)
{
  QCoreApplication application(argc, argv);
  if (application.arguments().contains(QStringLiteral("--request-handle")))
    return runCloudFixture(application.arguments());

  const std::vector<std::pair<std::string_view, std::function<void()>>> tests{
    {"cloud worker isolation and policy boundaries", cloudWorkerIsolationAndPolicyBoundaries},
    {"cloud worker throttles directory progress frames to batch boundaries",
     cloudWorkerThrottlesDirectoryProgressFramesToBatchBoundaries},
    {"slow native quantum diagnostic is bounded and path-free",
     slowNativeQuantumDiagnosticIsBoundedAndPathFree},
    {"producer publishes before consumer and respects 4096 bound",
     producerPublishesBeforeConsumerAndStopsAtBound},
    {"non-recursive authorization omits nested entries", nonRecursiveAuthorizationOmitsNestedEntries},
    {"empty root keeps zero-entry terminal batch visible",
     emptyRootKeepsTerminalBatchVisibleWithZeroEntries},
    {"byte bound accounts for long native paths", byteBoundAccountsForLongNativePaths},
    {"long terminal error paths retain a typed terminal",
     longTerminalErrorPathStillPublishesTypedTerminal},
    {"pause is stable and resume completes exact set",
     pauseFreezesProducerAndResumeCompletesExactSet},
    {"pause during native entry drains without deadlock",
     pauseArrivingDuringNativeEntryDrainsQuantumWithoutDeadlock},
    {"operation pause waits for native boundary and retains prefix",
     operationPauseWaitsForNativeBoundaryAndRetainsPrefix},
    {"operation pause retains delivered entry until resume",
     operationPauseRetainsDeliveredEntryUntilResume},
    {"operation pause under byte pressure preserves current entry",
     operationPauseUnderBytePressurePreservesCurrentEntry},
    {"cancellation drains once and releases authorized lease",
     cancellationDrainsOnceAndReleasesAuthorizedLease},
    {"external cancellation while queue is full stops and drains",
     externalCancellationWhileQueueFullStopsAndDrains},
    {"producer failure while queue is full publishes deferred failed terminal",
     producerFailureWhileQueueFullPublishesDeferredFailedTerminal},
    {"deferred terminal status survives throwing cancellation observer",
     deferredTerminalStatusSurvivesThrowingCancellationObserver},
    {"destruction with full queue releases authorized lease",
     destructionWithFullQueueReleasesAuthorizedLease},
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

  std::cout << "DirectoryDiscoveryStreamTests: " << passed << " passed, " << failed
            << " failed, " << skipped << " skipped\n";
  return failed == 0U ? 0 : 1;
}
