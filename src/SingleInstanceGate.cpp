#include "SingleInstanceGate.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QMetaObject>
#include <QtCore/QUuid>
#include <QtCore/QScopeGuard>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// This header depends on Windows declarations and must remain after windows.h.
#include <bcrypt.h>
#include <aclapi.h>
#include <sddl.h>
#endif

namespace {

constexpr std::array<std::uint8_t, 16> kActivateMessage{
  'F',
  'S',
  'D',
  'C',
  'A',
  'C',
  'T',
  '1',
  1,
  0,
  0,
  0,
  1,
  0,
  0,
  0,
};

#ifdef Q_OS_WIN

using namespace std::chrono_literals;

constexpr std::array<char, 8> kRendezvousMagic{'F', 'S', 'D', 'C', 'E', 'P', 'V', '1'};
constexpr std::size_t kRendezvousSize = 64;
constexpr std::size_t kRendezvousVersionOffset = 8;
constexpr std::size_t kRendezvousProcessIdOffset = 12;
constexpr std::size_t kRendezvousPipeSuffixOffset = 16;
constexpr std::size_t kPipeSuffixSize = 32;
constexpr std::uint32_t kRendezvousVersion = 1;
constexpr char kActivationAcknowledgement = '\x06';

class ScopedHandle final
{
public:
  ScopedHandle() = default;
  explicit ScopedHandle(HANDLE handle) : m_handle(handle)
  {}
  ~ScopedHandle()
  {
    reset();
  }

  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;

  ScopedHandle(ScopedHandle&& other) noexcept : m_handle(std::exchange(other.m_handle, nullptr))
  {}

  ScopedHandle& operator=(ScopedHandle&& other) noexcept
  {
    if (this != &other)
    {
      reset(std::exchange(other.m_handle, nullptr));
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

  [[nodiscard]] HANDLE release() noexcept
  {
    return std::exchange(m_handle, nullptr);
  }

  void reset(HANDLE handle = nullptr) noexcept
  {
    if (valid())
    {
      CloseHandle(m_handle);
    }
    m_handle = handle;
  }

private:
  HANDLE m_handle = nullptr;
};

class ScopedMappedView final
{
public:
  ScopedMappedView() = default;
  explicit ScopedMappedView(void* view) : m_view(view)
  {}
  ~ScopedMappedView()
  {
    reset();
  }

  ScopedMappedView(const ScopedMappedView&) = delete;
  ScopedMappedView& operator=(const ScopedMappedView&) = delete;

  [[nodiscard]] void* get() const noexcept
  {
    return m_view;
  }

  [[nodiscard]] bool valid() const noexcept
  {
    return m_view != nullptr;
  }

  void reset(void* view = nullptr) noexcept
  {
    if (m_view != nullptr)
    {
      UnmapViewOfFile(m_view);
    }
    m_view = view;
  }

private:
  void* m_view = nullptr;
};

class ScopedBoundaryDescriptor final
{
public:
  ScopedBoundaryDescriptor() = default;
  explicit ScopedBoundaryDescriptor(HANDLE descriptor) : m_descriptor(descriptor)
  {}
  ~ScopedBoundaryDescriptor()
  {
    reset();
  }

  ScopedBoundaryDescriptor(const ScopedBoundaryDescriptor&) = delete;
  ScopedBoundaryDescriptor& operator=(const ScopedBoundaryDescriptor&) = delete;

  [[nodiscard]] HANDLE get() const noexcept
  {
    return m_descriptor;
  }

  void reset(HANDLE descriptor = nullptr) noexcept
  {
    if (m_descriptor != nullptr)
    {
      DeleteBoundaryDescriptor(m_descriptor);
    }
    m_descriptor = descriptor;
  }

private:
  HANDLE m_descriptor = nullptr;
};

class ScopedPrivateNamespace final
{
public:
  ScopedPrivateNamespace() = default;
  explicit ScopedPrivateNamespace(HANDLE nameSpace, const bool creator = false)
    : m_namespace(nameSpace), m_creator(creator)
  {}

  ~ScopedPrivateNamespace()
  {
    reset();
  }

  ScopedPrivateNamespace(const ScopedPrivateNamespace&) = delete;
  ScopedPrivateNamespace& operator=(const ScopedPrivateNamespace&) = delete;

  [[nodiscard]] HANDLE get() const noexcept
  {
    return m_namespace;
  }

  [[nodiscard]] bool valid() const noexcept
  {
    return m_namespace != nullptr;
  }

  [[nodiscard]] bool creator() const noexcept
  {
    return m_creator;
  }

  void reset(HANDLE nameSpace = nullptr, const bool creator = false) noexcept
  {
    if (m_namespace != nullptr)
    {
      ClosePrivateNamespace(m_namespace, m_creator ? PRIVATE_NAMESPACE_FLAG_DESTROY : 0);
    }
    m_namespace = nameSpace;
    m_creator = creator;
  }

private:
  HANDLE m_namespace = nullptr;
  bool m_creator = false;
};

class ScopedLocalMemory final
{
public:
  ScopedLocalMemory() = default;
  explicit ScopedLocalMemory(HLOCAL memory) : m_memory(memory)
  {}
  ~ScopedLocalMemory()
  {
    reset();
  }

  ScopedLocalMemory(const ScopedLocalMemory&) = delete;
  ScopedLocalMemory& operator=(const ScopedLocalMemory&) = delete;

  [[nodiscard]] void* get() const noexcept
  {
    return m_memory;
  }

  void reset(HLOCAL memory = nullptr) noexcept
  {
    if (m_memory != nullptr)
    {
      LocalFree(m_memory);
    }
    m_memory = memory;
  }

private:
  HLOCAL m_memory = nullptr;
};

void writeLittleEndian32(std::byte* destination, const std::uint32_t value) noexcept
{
  destination[0] = static_cast<std::byte>(value & 0xffU);
  destination[1] = static_cast<std::byte>((value >> 8U) & 0xffU);
  destination[2] = static_cast<std::byte>((value >> 16U) & 0xffU);
  destination[3] = static_cast<std::byte>((value >> 24U) & 0xffU);
}

[[nodiscard]] std::uint32_t readLittleEndian32(const std::byte* source) noexcept
{
  return static_cast<std::uint32_t>(std::to_integer<unsigned char>(source[0]))
         | (static_cast<std::uint32_t>(std::to_integer<unsigned char>(source[1])) << 8U)
         | (static_cast<std::uint32_t>(std::to_integer<unsigned char>(source[2])) << 16U)
         | (static_cast<std::uint32_t>(std::to_integer<unsigned char>(source[3])) << 24U);
}

[[nodiscard]] bool isLowerHexSuffix(const QByteArrayView suffix) noexcept
{
  return suffix.size() == static_cast<qsizetype>(kPipeSuffixSize)
         && std::all_of(suffix.cbegin(), suffix.cend(), [](const char character) {
              return (character >= '0' && character <= '9')
                     || (character >= 'a' && character <= 'f');
            });
}

[[nodiscard]] QString windowsError(const QString& operation, const DWORD error = GetLastError())
{
  return QStringLiteral("%1 failed with Windows error %2.").arg(operation).arg(error);
}

[[nodiscard]] std::vector<std::byte> tokenUserSid(const HANDLE token)
{
  DWORD requiredBytes = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &requiredBytes);
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || requiredBytes == 0)
  {
    return {};
  }

  std::vector<std::byte> tokenInformation(requiredBytes);
  if (!GetTokenInformation(
        token, TokenUser, tokenInformation.data(), requiredBytes, &requiredBytes))
  {
    return {};
  }

  const auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(tokenInformation.data());
  const DWORD sidLength = GetLengthSid(tokenUser->User.Sid);
  if (sidLength == 0)
  {
    return {};
  }

  std::vector<std::byte> sid(sidLength);
  if (!CopySid(sidLength, sid.data(), tokenUser->User.Sid))
  {
    return {};
  }
  return sid;
}

[[nodiscard]] std::vector<std::byte> currentUserSid()
{
  HANDLE rawToken = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken))
  {
    return {};
  }
  const ScopedHandle token(rawToken);
  return tokenUserSid(token.get());
}

[[nodiscard]] std::vector<std::byte> tokenIntegritySid(const HANDLE token)
{
  DWORD requiredBytes = 0;
  GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &requiredBytes);
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || requiredBytes < sizeof(TOKEN_MANDATORY_LABEL))
  {
    return {};
  }

  std::vector<std::byte> tokenInformation(requiredBytes);
  if (!GetTokenInformation(
        token, TokenIntegrityLevel, tokenInformation.data(), requiredBytes, &requiredBytes))
  {
    return {};
  }

  const auto* tokenLabel = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(tokenInformation.data());
  if (tokenLabel->Label.Sid == nullptr || !IsValidSid(tokenLabel->Label.Sid))
  {
    return {};
  }

  const DWORD sidLength = GetLengthSid(tokenLabel->Label.Sid);
  if (sidLength == 0)
  {
    return {};
  }

  std::vector<std::byte> sid(sidLength);
  if (!CopySid(sidLength, sid.data(), tokenLabel->Label.Sid))
  {
    return {};
  }
  return sid;
}

[[nodiscard]] std::vector<std::byte> currentIntegritySid()
{
  HANDLE rawToken = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken))
  {
    return {};
  }
  const ScopedHandle token(rawToken);
  return tokenIntegritySid(token.get());
}

[[nodiscard]] QString sidString(const std::vector<std::byte>& sid)
{
  if (sid.empty())
  {
    return {};
  }

  LPWSTR rawSidString = nullptr;
  if (!ConvertSidToStringSidW(
        const_cast<void*>(static_cast<const void*>(sid.data())), &rawSidString))
  {
    return {};
  }
  const ScopedLocalMemory memory(rawSidString);
  return QString::fromWCharArray(rawSidString);
}

[[nodiscard]] bool tokenBelongsToIdentity(
  const HANDLE token,
  const std::vector<std::byte>& expectedSid,
  const std::vector<std::byte>& expectedIntegritySid)
{
  const std::vector<std::byte> actualSid = tokenUserSid(token);
  const std::vector<std::byte> actualIntegritySid = tokenIntegritySid(token);
  return !actualSid.empty() && !expectedSid.empty() && !actualIntegritySid.empty()
         && !expectedIntegritySid.empty()
         && EqualSid(
              const_cast<void*>(static_cast<const void*>(actualSid.data())),
              const_cast<void*>(static_cast<const void*>(expectedSid.data())))
              != FALSE
         && EqualSid(
              const_cast<void*>(static_cast<const void*>(actualIntegritySid.data())),
              const_cast<void*>(static_cast<const void*>(expectedIntegritySid.data())))
              != FALSE;
}

[[nodiscard]] bool
  processBelongsToIdentity(
    const DWORD processId,
    const std::vector<std::byte>& expectedSid,
    const std::vector<std::byte>& expectedIntegritySid)
{
  if (processId == 0)
  {
    return false;
  }

  const ScopedHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId));
  if (!process.valid())
  {
    return false;
  }

  HANDLE rawToken = nullptr;
  if (!OpenProcessToken(process.get(), TOKEN_QUERY, &rawToken))
  {
    return false;
  }
  const ScopedHandle token(rawToken);
  return tokenBelongsToIdentity(token.get(), expectedSid, expectedIntegritySid);
}

[[nodiscard]] bool
  connectedClientBelongsToIdentity(
    const HANDLE pipe,
    const std::vector<std::byte>& expectedSid,
    const std::vector<std::byte>& expectedIntegritySid)
{
  ULONG clientProcessId = 0;
  return GetNamedPipeClientProcessId(pipe, &clientProcessId) != FALSE
         && processBelongsToIdentity(clientProcessId, expectedSid, expectedIntegritySid);
}

[[nodiscard]] bool waitForOverlapped(
  const HANDLE operationEvent, const HANDLE stopEvent, const DWORD timeoutMilliseconds)
{
  const std::array handles{stopEvent, operationEvent};
  return WaitForMultipleObjects(
           static_cast<DWORD>(handles.size()), handles.data(), FALSE, timeoutMilliseconds)
         == WAIT_OBJECT_0 + 1;
}

void cancelAndDrainOverlapped(const HANDLE handle, OVERLAPPED* operation) noexcept
{
  if (handle == nullptr || handle == INVALID_HANDLE_VALUE || operation == nullptr)
  {
    return;
  }

  static_cast<void>(CancelIoEx(handle, operation));
  DWORD transferred = 0;
  static_cast<void>(GetOverlappedResult(handle, operation, &transferred, TRUE));
}

#endif

}  // namespace

class SingleInstanceGate::Impl final
{
public:
#ifdef Q_OS_WIN
  ~Impl()
  {
    stop();
  }

  [[nodiscard]] bool initializeSecurity(QString* errorMessage)
  {
    userSid = currentUserSid();
    integritySid = currentIntegritySid();
    const QString currentSid = sidString(userSid);
    const QString currentIntegrity = sidString(integritySid);
    if (userSid.empty() || currentSid.isEmpty() || integritySid.empty() || currentIntegrity.isEmpty())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = windowsError(QStringLiteral("Reading the current user identity"));
      }
      return false;
    }

    // The DACL is limited to the user, plus a protected no-write-up label at the caller's integrity
    // level. The private-namespace boundary below gets the same label, so a lower-integrity process
    // cannot create the namespace or its kernel objects first.
    const QString sddl = QStringLiteral("D:P(A;;GA;;;%1)S:(ML;;NW;;;%2)")
                           .arg(currentSid, currentIntegrity);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          reinterpret_cast<LPCWSTR>(sddl.utf16()), SDDL_REVISION_1, &descriptor, nullptr))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = windowsError(QStringLiteral("Creating the single-instance DACL"));
      }
      return false;
    }

    securityDescriptor.reset(static_cast<HLOCAL>(descriptor));
    securityAttributes.nLength = sizeof(securityAttributes);
    securityAttributes.lpSecurityDescriptor = securityDescriptor.get();
    securityAttributes.bInheritHandle = FALSE;
    return true;
  }

  [[nodiscard]] bool
    initializePrivateNamespace(const QByteArray& namespaceDigest, QString* errorMessage)
  {
    const QString digestText = QString::fromLatin1(namespaceDigest.left(32));
    // The boundary carries the user SID and the integrity label, so a lower-integrity process of
    // the same user cannot open or pre-create it.
    namespaceAlias = QStringLiteral("FSDC2_%1").arg(digestText);
    const QString boundaryName =
      QStringLiteral("FS_Dedup_Cleaner_%1").arg(QString::fromLatin1(namespaceDigest));

    HANDLE descriptor =
      CreateBoundaryDescriptorW(reinterpret_cast<LPCWSTR>(boundaryName.utf16()), 0);
    if (descriptor == nullptr)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = windowsError(QStringLiteral("Creating the private-namespace boundary"));
      }
      return false;
    }
    if (!AddSIDToBoundaryDescriptor(
          &descriptor, const_cast<void*>(static_cast<const void*>(userSid.data()))))
    {
      const DWORD error = GetLastError();
      DeleteBoundaryDescriptor(descriptor);
      if (errorMessage != nullptr)
      {
        *errorMessage =
          windowsError(QStringLiteral("Binding the current SID to the private namespace"), error);
      }
      return false;
    }
    if (!AddIntegrityLabelToBoundaryDescriptor(
          &descriptor, const_cast<void*>(static_cast<const void*>(integritySid.data()))))
    {
      const DWORD error = GetLastError();
      DeleteBoundaryDescriptor(descriptor);
      if (errorMessage != nullptr)
      {
        *errorMessage = windowsError(
          QStringLiteral("Binding the current integrity level to the private namespace"), error);
      }
      return false;
    }
    boundaryDescriptor.reset(descriptor);

    const QString deterministicAlias = namespaceAlias;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    DWORD lastError = ERROR_PATH_NOT_FOUND;
    while (std::chrono::steady_clock::now() < deadline)
    {
      namespaceAlias = deterministicAlias;
      SetLastError(ERROR_SUCCESS);
      HANDLE nameSpace = CreatePrivateNamespaceW(
        &securityAttributes,
        boundaryDescriptor.get(),
        reinterpret_cast<LPCWSTR>(namespaceAlias.utf16()));
      if (nameSpace != nullptr)
      {
        privateNamespace.reset(nameSpace, true);
        return true;
      }

      const DWORD createError = GetLastError();
      if (createError != ERROR_ALREADY_EXISTS)
      {
        lastError = createError;
        break;
      }

      nameSpace = OpenPrivateNamespaceW(
        boundaryDescriptor.get(), reinterpret_cast<LPCWSTR>(namespaceAlias.utf16()));
      if (nameSpace == nullptr && GetLastError() == ERROR_DUP_NAME)
      {
        // Alias prefixes are per process. An embedding host may already have mapped the
        // deterministic alias, so use another local prefix for the same SID-bound namespace.
        namespaceAlias = QStringLiteral("FSDC_%1").arg(QUuid::createUuid().toString(QUuid::Id128));
        nameSpace = OpenPrivateNamespaceW(
          boundaryDescriptor.get(), reinterpret_cast<LPCWSTR>(namespaceAlias.utf16()));
      }
      if (nameSpace != nullptr)
      {
        privateNamespace.reset(nameSpace, false);
        return true;
      }

      lastError = GetLastError();
      if (lastError != ERROR_PATH_NOT_FOUND)
      {
        break;
      }
      std::this_thread::sleep_for(10ms);
    }

    if (errorMessage != nullptr)
    {
      *errorMessage =
        windowsError(QStringLiteral("Opening the SID-bound private namespace"), lastError);
    }
    return false;
  }

  [[nodiscard]] bool namespaceCreator() const noexcept
  {
    return privateNamespace.creator();
  }

  [[nodiscard]] QString privateObjectName(const QString& leaf) const
  {
    return QStringLiteral("%1\\%2").arg(namespaceAlias, leaf);
  }

  [[nodiscard]] bool openPrimaryMutex(const QString& mutexName, QString* errorMessage)
  {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    DWORD lastError = ERROR_FILE_NOT_FOUND;
    while (std::chrono::steady_clock::now() < deadline)
    {
      mutex.reset(OpenMutexW(
        SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, reinterpret_cast<LPCWSTR>(mutexName.utf16())));
      if (mutex.valid())
      {
        return true;
      }
      lastError = GetLastError();
      if (lastError != ERROR_FILE_NOT_FOUND && lastError != ERROR_INVALID_HANDLE)
      {
        break;
      }
      std::this_thread::sleep_for(10ms);
    }

    if (errorMessage != nullptr)
    {
      *errorMessage = windowsError(QStringLiteral("Opening the primary-instance mutex"), lastError);
    }
    return false;
  }

  [[nodiscard]] bool generatePipeName(QString* errorMessage)
  {
    std::array<unsigned char, 16> randomBytes{};
    if (
      BCryptGenRandom(
        nullptr,
        randomBytes.data(),
        static_cast<ULONG>(randomBytes.size()),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG)
      != 0)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral(
          "Windows cryptographic random generation failed for the activation endpoint.");
      }
      return false;
    }

    pipeSuffix = QByteArray(
                   reinterpret_cast<const char*>(randomBytes.data()),
                   static_cast<qsizetype>(randomBytes.size()))
                   .toHex();
    pipeName =
      QStringLiteral("\\\\.\\pipe\\FS_Dedup_Cleaner_%1").arg(QString::fromLatin1(pipeSuffix));
    expectedServerProcessId = GetCurrentProcessId();
    return true;
  }

  [[nodiscard]] bool publishRendezvous(QString* errorMessage)
  {
    const QString mappingName = privateObjectName(QStringLiteral("ActivationEndpointV1"));
    SetLastError(ERROR_SUCCESS);
    rendezvousMapping.reset(CreateFileMappingW(
      INVALID_HANDLE_VALUE,
      &securityAttributes,
      PAGE_READWRITE,
      0,
      static_cast<DWORD>(kRendezvousSize),
      reinterpret_cast<LPCWSTR>(mappingName.utf16())));
    if (!rendezvousMapping.valid())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = windowsError(QStringLiteral("Creating the activation rendezvous"));
      }
      return false;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = QStringLiteral("The private activation rendezvous was already occupied.");
      }
      return false;
    }

    ScopedMappedView view(MapViewOfFile(
      rendezvousMapping.get(), FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(kRendezvousSize)));
    if (!view.valid())
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = windowsError(QStringLiteral("Mapping the activation rendezvous"));
      }
      return false;
    }

    auto* bytes = static_cast<std::byte*>(view.get());
    std::memset(bytes, 0, kRendezvousSize);
    writeLittleEndian32(bytes + kRendezvousVersionOffset, kRendezvousVersion);
    writeLittleEndian32(bytes + kRendezvousProcessIdOffset, expectedServerProcessId);
    std::memcpy(bytes + kRendezvousPipeSuffixOffset, pipeSuffix.constData(), kPipeSuffixSize);
    MemoryBarrier();
    std::memcpy(bytes, kRendezvousMagic.data(), kRendezvousMagic.size());
    if (!FlushViewOfFile(view.get(), kRendezvousSize))
    {
      if (errorMessage != nullptr)
      {
        *errorMessage = windowsError(QStringLiteral("Publishing the activation rendezvous"));
      }
      return false;
    }
    return true;
  }

  [[nodiscard]] bool loadRendezvous(QString* errorMessage)
  {
    const QString mappingName = privateObjectName(QStringLiteral("ActivationEndpointV1"));
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    DWORD lastError = ERROR_FILE_NOT_FOUND;
    while (std::chrono::steady_clock::now() < deadline)
    {
      ScopedHandle mapping(
        OpenFileMappingW(FILE_MAP_READ, FALSE, reinterpret_cast<LPCWSTR>(mappingName.utf16())));
      if (mapping.valid())
      {
        ScopedMappedView view(
          MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(kRendezvousSize)));
        if (view.valid())
        {
          std::array<std::byte, kRendezvousSize> record{};
          std::memcpy(record.data(), view.get(), record.size());
          const QByteArrayView suffix(
            reinterpret_cast<const char*>(record.data() + kRendezvousPipeSuffixOffset),
            static_cast<qsizetype>(kPipeSuffixSize));
          if (
            std::memcmp(record.data(), kRendezvousMagic.data(), kRendezvousMagic.size()) == 0
            && readLittleEndian32(record.data() + kRendezvousVersionOffset) == kRendezvousVersion
            && isLowerHexSuffix(suffix))
          {
            expectedServerProcessId =
              readLittleEndian32(record.data() + kRendezvousProcessIdOffset);
            if (
              expectedServerProcessId != 0
              && processBelongsToIdentity(expectedServerProcessId, userSid, integritySid))
            {
              pipeSuffix = QByteArray(suffix.data(), suffix.size());
              pipeName = QStringLiteral("\\\\.\\pipe\\FS_Dedup_Cleaner_%1")
                           .arg(QString::fromLatin1(pipeSuffix));
              return true;
            }
          }
          lastError = ERROR_INVALID_DATA;
        }
        else
        {
          lastError = GetLastError();
        }
      }
      else
      {
        lastError = GetLastError();
      }
      std::this_thread::sleep_for(10ms);
    }

    if (errorMessage != nullptr)
    {
      *errorMessage =
        windowsError(QStringLiteral("Reading the private activation rendezvous"), lastError);
    }
    return false;
  }

  [[nodiscard]] HANDLE createServerPipe() const
  {
    return CreateNamedPipeW(
      reinterpret_cast<LPCWSTR>(pipeName.utf16()),
      PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
      1,
      64,
      64,
      1'000,
      const_cast<SECURITY_ATTRIBUTES*>(&securityAttributes));
  }

  [[nodiscard]] bool verifyPipeServer(const HANDLE pipe) const
  {
    ULONG serverProcessId = 0;
    return GetNamedPipeServerProcessId(pipe, &serverProcessId) != FALSE
           && serverProcessId != 0
           && serverProcessId == expectedServerProcessId
           && processBelongsToIdentity(serverProcessId, userSid, integritySid);
  }

  [[nodiscard]] bool sendActivate(QString* errorMessage) const
  {
    constexpr auto retryBudget = 2s;
    const auto deadline = std::chrono::steady_clock::now() + retryBudget;
    DWORD lastError = ERROR_FILE_NOT_FOUND;
    while (std::chrono::steady_clock::now() < deadline)
    {
      const ScopedHandle pipe(CreateFileW(
        reinterpret_cast<LPCWSTR>(pipeName.utf16()),
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
        nullptr));
      if (pipe.valid())
      {
        if (!verifyPipeServer(pipe.get()))
        {
          if (errorMessage != nullptr)
          {
            *errorMessage =
              QStringLiteral("The activation pipe server is not owned by the current user.");
          }
          return false;
        }

        DWORD readMode = PIPE_READMODE_MESSAGE;
        if (!SetNamedPipeHandleState(pipe.get(), &readMode, nullptr, nullptr))
        {
          lastError = GetLastError();
          break;
        }

        const QByteArray message = SingleInstanceGate::activationMessage();
        const ScopedHandle operationEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!operationEvent.valid())
        {
          lastError = GetLastError();
          break;
        }

        OVERLAPPED operation{};
        operation.hEvent = operationEvent.get();
        char acknowledgement = 0;
        DWORD bytesRead = 0;
        bool transactionPending = false;
        bool transactionCompleted = TransactNamedPipe(
                                      pipe.get(),
                                      const_cast<char*>(message.constData()),
                                      static_cast<DWORD>(message.size()),
                                      &acknowledgement,
                                      sizeof(acknowledgement),
                                      &bytesRead,
                                      &operation)
                                    != FALSE;
        if (!transactionCompleted)
        {
          lastError = GetLastError();
          if (lastError == ERROR_IO_PENDING)
          {
            transactionPending = true;
            if (WaitForSingleObject(operationEvent.get(), 2'000) == WAIT_OBJECT_0)
            {
              transactionCompleted =
                GetOverlappedResult(pipe.get(), &operation, &bytesRead, FALSE) != FALSE;
              transactionPending = false;
              if (!transactionCompleted)
              {
                lastError = GetLastError();
              }
            }
          }
        }
        if (transactionPending)
        {
          cancelAndDrainOverlapped(pipe.get(), &operation);
          lastError = ERROR_SEM_TIMEOUT;
        }
        if (
          transactionCompleted && bytesRead == sizeof(acknowledgement)
          && acknowledgement == kActivationAcknowledgement)
        {
          return true;
        }
      }
      else
      {
        lastError = GetLastError();
        if (lastError != ERROR_PIPE_BUSY && lastError != ERROR_FILE_NOT_FOUND)
        {
          break;
        }
      }

      WaitNamedPipeW(reinterpret_cast<LPCWSTR>(pipeName.utf16()), 100);
    }

    if (errorMessage != nullptr)
    {
      *errorMessage = windowsError(QStringLiteral("Sending the activation message"), lastError);
    }
    return false;
  }

  void startServer(SingleInstanceGate* owner, HANDLE initialPipe)
  {
    server = std::jthread([this, owner, firstPipe = ScopedHandle(initialPipe)](
                            const std::stop_token stopToken) mutable {
      ScopedHandle pipe(std::move(firstPipe));
      while (!stopToken.stop_requested())
      {
        ScopedHandle operationEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!operationEvent.valid())
        {
          break;
        }

        OVERLAPPED operation{};
        operation.hEvent = operationEvent.get();
        bool connectPending = false;
        bool connected = ConnectNamedPipe(pipe.get(), &operation) != FALSE;
        if (!connected)
        {
          const DWORD error = GetLastError();
          if (error == ERROR_PIPE_CONNECTED)
          {
            connected = true;
          }
          else if (error == ERROR_IO_PENDING)
          {
            connectPending = true;
            if (waitForOverlapped(operationEvent.get(), stopEvent.get(), INFINITE))
            {
              DWORD transferred = 0;
              connected = GetOverlappedResult(pipe.get(), &operation, &transferred, FALSE) != FALSE;
              connectPending = false;
            }
          }
        }

        if (connectPending)
        {
          cancelAndDrainOverlapped(pipe.get(), &operation);
        }
        if (stopToken.stop_requested() || WaitForSingleObject(stopEvent.get(), 0) == WAIT_OBJECT_0)
        {
          break;
        }

        bool validMessage = false;
        const bool clientOwned =
          connected && connectedClientBelongsToIdentity(pipe.get(), userSid, integritySid);
        if (clientOwned)
        {
          std::array<char, kActivateMessage.size() + 1> buffer{};
          ResetEvent(operationEvent.get());
          operation = {};
          operation.hEvent = operationEvent.get();
          DWORD bytesRead = 0;
          bool readPending = false;
          bool readCompleted =
            ReadFile(
              pipe.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &bytesRead, &operation)
            != FALSE;
          if (!readCompleted && GetLastError() == ERROR_IO_PENDING)
          {
            readPending = true;
            if (waitForOverlapped(operationEvent.get(), stopEvent.get(), 2'000))
            {
              readCompleted =
                GetOverlappedResult(pipe.get(), &operation, &bytesRead, FALSE) != FALSE;
              readPending = false;
            }
          }
          if (readPending)
          {
            cancelAndDrainOverlapped(pipe.get(), &operation);
          }

          validMessage = readCompleted
                         && SingleInstanceGate::isValidActivationMessage(
                           QByteArrayView(buffer.data(), static_cast<qsizetype>(bytesRead)));
        }

        if (validMessage)
        {
          ResetEvent(operationEvent.get());
          operation = {};
          operation.hEvent = operationEvent.get();
          DWORD bytesWritten = 0;
          bool writePending = false;
          bool writeCompleted = WriteFile(
                                  pipe.get(),
                                  &kActivationAcknowledgement,
                                  sizeof(kActivationAcknowledgement),
                                  &bytesWritten,
                                  &operation)
                                != FALSE;
          if (!writeCompleted && GetLastError() == ERROR_IO_PENDING)
          {
            writePending = true;
            if (waitForOverlapped(operationEvent.get(), stopEvent.get(), 2'000))
            {
              writeCompleted =
                GetOverlappedResult(pipe.get(), &operation, &bytesWritten, FALSE) != FALSE;
              writePending = false;
            }
          }
          if (writePending)
          {
            cancelAndDrainOverlapped(pipe.get(), &operation);
          }
          validMessage = writeCompleted && bytesWritten == sizeof(kActivationAcknowledgement);
        }

        DisconnectNamedPipe(pipe.get());

        if (validMessage)
        {
          QMetaObject::invokeMethod(
            owner, [owner]() { owner->deliverActivation(); }, Qt::QueuedConnection);
        }
      }
    });
  }

  void stop()
  {
    if (server.joinable())
    {
      server.request_stop();
      if (stopEvent.valid())
      {
        SetEvent(stopEvent.get());
      }
      server.join();
    }
    rendezvousMapping.reset();
    if (mutex.valid())
    {
      if (privateNamespace.creator())
      {
        ReleaseMutex(mutex.get());
      }
      mutex.reset();
    }
    stopEvent.reset();
    privateNamespace.reset();
    boundaryDescriptor.reset();
    securityDescriptor.reset();
  }

  std::vector<std::byte> userSid;
  std::vector<std::byte> integritySid;
  QString namespaceAlias;
  QByteArray pipeSuffix;
  QString pipeName;
  DWORD expectedServerProcessId = 0;
  SECURITY_ATTRIBUTES securityAttributes{};
  ScopedLocalMemory securityDescriptor;
  ScopedBoundaryDescriptor boundaryDescriptor;
  ScopedPrivateNamespace privateNamespace;
  ScopedHandle mutex;
  ScopedHandle rendezvousMapping;
  ScopedHandle stopEvent;
  ScopedHandle dataDirectoryLock;
  std::jthread server;
#endif
};

SingleInstanceGate::SingleInstanceGate(QObject* parent)
  : QObject(parent), m_impl(std::make_unique<Impl>())
{}

SingleInstanceGate::~SingleInstanceGate() = default;

SingleInstanceGate::Role
  SingleInstanceGate::initialize(const QString& instanceNamespace, QString* errorMessage)
{
  if (instanceNamespace.isEmpty())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral("The single-instance namespace is empty.");
    }
    return Role::Error;
  }

#ifdef Q_OS_WIN
  if (!m_impl->initializeSecurity(errorMessage))
  {
    return Role::Error;
  }

  const QByteArray namespaceDigest =
    QCryptographicHash::hash(instanceNamespace.toUtf8(), QCryptographicHash::Sha256)
      .toHex()
      .left(32);
  if (!m_impl->initializePrivateNamespace(namespaceDigest, errorMessage))
  {
    m_impl->stop();
    return Role::Error;
  }
  const QString mutexName = m_impl->privateObjectName(QStringLiteral("PrimaryInstance"));

  if (!m_impl->namespaceCreator())
  {
    if (!m_impl->openPrimaryMutex(mutexName, errorMessage) || !m_impl->loadRendezvous(errorMessage))
    {
      return Role::Error;
    }
    return m_impl->sendActivate(errorMessage) ? Role::SecondaryActivated : Role::Error;
  }

  SetLastError(ERROR_SUCCESS);
  m_impl->mutex.reset(
    CreateMutexW(&m_impl->securityAttributes, TRUE, reinterpret_cast<LPCWSTR>(mutexName.utf16())));
  const DWORD mutexCreateError = GetLastError();
  if (!m_impl->mutex.valid())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = windowsError(QStringLiteral("Creating the per-user instance mutex"));
    }
    m_impl->stop();
    return Role::Error;
  }

  if (mutexCreateError == ERROR_ALREADY_EXISTS)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = QStringLiteral(
        "The newly created private namespace already contained a primary-instance mutex.");
    }
    m_impl->stop();
    return Role::Error;
  }

  if (!m_impl->generatePipeName(errorMessage))
  {
    m_impl->stop();
    return Role::Error;
  }
  m_impl->stopEvent.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!m_impl->stopEvent.valid())
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = windowsError(QStringLiteral("Creating the activation stop event"));
    }
    m_impl->stop();
    return Role::Error;
  }

  const HANDLE initialPipe = m_impl->createServerPipe();
  if (initialPipe == INVALID_HANDLE_VALUE)
  {
    if (errorMessage != nullptr)
    {
      *errorMessage = windowsError(QStringLiteral("Creating the SID-only activation pipe"));
    }
    m_impl->stop();
    return Role::Error;
  }
  if (!m_impl->publishRendezvous(errorMessage))
  {
    CloseHandle(initialPipe);
    m_impl->stop();
    return Role::Error;
  }
  m_impl->startServer(this, initialPipe);
  return Role::Primary;
#else
  Q_UNUSED(errorMessage)
  return Role::Primary;
#endif
}

bool SingleInstanceGate::claimDataDirectory(const QString& directory)
{
#ifdef Q_OS_WIN
  if (!QDir().mkpath(directory))
  {
    return true;  // Startup reports an unusable data folder itself.
  }
  const QString lockPath =
    QDir::toNativeSeparators(QDir(directory).filePath(QStringLiteral("instance.lock")));
  // Another instance may still be closing.
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (true)
  {
    // Sharing reads keeps antivirus and backup tools from looking like a second instance.
    const HANDLE lock = CreateFileW(
      reinterpret_cast<LPCWSTR>(lockPath.utf16()),
      GENERIC_WRITE,
      FILE_SHARE_READ,
      nullptr,
      OPEN_ALWAYS,
      FILE_ATTRIBUTE_NORMAL,
      nullptr);
    if (lock != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION)
    {
      m_impl->dataDirectoryLock.reset(lock);
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::sleep_for(50ms);
  }
#else
  Q_UNUSED(directory)
  return true;
#endif
}

void SingleInstanceGate::setActivationHandler(std::function<void()> handler)
{
  m_activationHandler = std::move(handler);
  if (m_activationHandler && m_activationPending)
  {
    m_activationPending = false;
    m_activationHandler();
  }
}

QByteArray SingleInstanceGate::activationMessage()
{
  return QByteArray(
    reinterpret_cast<const char*>(kActivateMessage.data()),
    static_cast<qsizetype>(kActivateMessage.size()));
}

bool SingleInstanceGate::isValidActivationMessage(const QByteArrayView message) noexcept
{
  return message.size() == static_cast<qsizetype>(kActivateMessage.size())
         && std::memcmp(message.data(), kActivateMessage.data(), kActivateMessage.size()) == 0;
}

void SingleInstanceGate::deliverActivation()
{
  if (m_activationHandler)
  {
    m_activationHandler();
    return;
  }
  m_activationPending = true;
}
