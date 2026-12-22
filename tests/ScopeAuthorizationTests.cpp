#include "BoundedScopeRevalidation.h"
#include "FileIdentityQt.h"
#include "IntrinsicPathPolicy.h"
#include "PathUtils.h"
#include "ScopeAuthorization.h"
#include "WorkScheduler.h"

#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QScopeGuard>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtTest/QTest>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace {

using namespace std::chrono_literals;

static_assert(!std::is_default_constructible_v<dedup::AuthorizedScope>);
static_assert(!std::is_copy_constructible_v<dedup::AuthorizedScope>);
static_assert(!std::is_copy_assignable_v<dedup::AuthorizedScope>);
static_assert(std::is_move_constructible_v<dedup::AuthorizedScope>);
static_assert(!std::is_default_constructible_v<dedup::AuthorizedPath>);
static_assert(!std::is_copy_constructible_v<dedup::AuthorizedPath>);
static_assert(!std::is_copy_assignable_v<dedup::AuthorizedPath>);
static_assert(std::is_move_constructible_v<dedup::AuthorizedPath>);
static_assert(!std::is_move_assignable_v<dedup::AuthorizedPath>);
static_assert(!std::is_copy_constructible_v<dedup::ScopeAuthorizationSnapshot>);

bool writeFile(const QString& path)
{
  QFile file(path);
  return file.open(QIODevice::WriteOnly) && file.write("scope authorization test") >= 0;
}

struct AuthorizationHookLatch final
{
  std::mutex mutex;
  std::condition_variable condition;
  bool entered = false;
  bool release = false;
};

void releaseAuthorizationHook(const std::shared_ptr<AuthorizationHookLatch>& latch) noexcept
{
  {
    const std::lock_guard lock(latch->mutex);
    latch->release = true;
  }
  latch->condition.notify_all();
}

class AuthorizationHookCleanup final
{
public:
  explicit AuthorizationHookCleanup(std::shared_ptr<AuthorizationHookLatch> latch)
    : m_latch(std::move(latch))
  {}

  ~AuthorizationHookCleanup()
  {
    releaseAuthorizationHook(m_latch);
    dedup::ScopeAuthorizationOptions reapOptions;
    reapOptions.planTimeout = 25ms;
    for (int attempt = 0; attempt < 200; ++attempt)
    {
      const dedup::ScopeAuthorizationResult reap =
        dedup::authorizePersistedScopes(std::move(reapOptions), QVector<dedup::PersistedScope>{});
      if (
        reap.completion != dedup::ScopeAuthorizationCompletion::WorkerOccupied
        && reap.completion != dedup::ScopeAuthorizationCompletion::QuarantineOccupied)
      {
        return;
      }
      reapOptions = {};
      reapOptions.planTimeout = 25ms;
      std::this_thread::sleep_for(2ms);
    }
  }

private:
  std::shared_ptr<AuthorizationHookLatch> m_latch;
};

dedup::AuthorizedPathResult openAuthorizedPathForTesting(
  const dedup::ScopeAuthorizationSnapshot& snapshot,
  const qsizetype scopeIndex,
  const std::filesystem::path& relativePath)
{
  dedup::OperationHandleBudget::Lease exactReservation;
  const qsizetype required = dedup::authorizedPathHandleReservation(relativePath);
  if (snapshot.handleBudget() && required > 0)
  {
    auto admission = snapshot.handleBudget()->tryAcquire(required);
    if (admission)
    {
      exactReservation = std::move(admission.lease);
    }
  }
  return dedup::openAuthorizedPathForRead(
    snapshot, scopeIndex, relativePath, std::move(exactReservation));
}

dedup::AuthorizedDirectoryProofResult openAuthorizedDirectoryProofForTesting(
  const dedup::ScopeAuthorizationSnapshot& snapshot,
  const qsizetype scopeIndex,
  const std::filesystem::path& relativePath)
{
  dedup::OperationHandleBudget::Lease exactReservation;
  const qsizetype required = dedup::authorizedPathHandleReservation(relativePath);
  if (snapshot.handleBudget() && required > 0)
  {
    auto admission = snapshot.handleBudget()->tryAcquire(required);
    if (admission)
    {
      exactReservation = std::move(admission.lease);
    }
  }
  return dedup::openAuthorizedDirectoryProof(
    snapshot, scopeIndex, relativePath, std::move(exactReservation));
}

dedup::AuthorizedPathResult openAuthorizedPathFromDirectoryProofForTesting(
  const dedup::ScopeAuthorizationSnapshot& snapshot,
  const dedup::AuthorizedDirectoryProof& directoryProof,
  const std::filesystem::path& relativePath)
{
  dedup::OperationHandleBudget::Lease exactReservation;
  const qsizetype required = dedup::authorizedPathHandleReservation(relativePath);
  if (snapshot.handleBudget() && required > 0)
  {
    auto admission = snapshot.handleBudget()->tryAcquire(required);
    if (admission)
    {
      exactReservation = std::move(admission.lease);
    }
  }
  return dedup::openAuthorizedPathForRead(
    snapshot, directoryProof, relativePath, std::move(exactReservation));
}

dedup::PhysicalIdentityResult revalidateAuthorizedScopeForTesting(
  const dedup::ScopeAuthorizationSnapshot& snapshot,
  const qsizetype scopeIndex,
  const std::function<void()>& observer = {})
{
  dedup::OperationHandleBudget::Lease headroom;
  if (snapshot.handleBudget())
  {
    auto admission = snapshot.handleBudget()->tryAcquire(
      dedup::maximumScopeRevalidationHandleReservation(snapshot));
    if (admission)
    {
      headroom = std::move(admission.lease);
    }
  }
  return dedup::revalidateAuthorizedScopeLocator(snapshot, scopeIndex, headroom, observer);
}

dedup::PhysicalIdentityResult revalidateAuthorizedPathForTesting(
  const dedup::AuthorizedPath& path,
  const dedup::ScopeAuthorizationSnapshot& snapshot,
  const std::function<void()>& observer = {},
  const dedup::ScopeAuthorizationTestingHooks* testingHooks = nullptr)
{
  const qsizetype required = dedup::authorizedPathRevalidationHeadroomReservation(path, snapshot);
  dedup::OperationHandleBudget::Lease headroom;
  if (snapshot.handleBudget())
  {
    auto admission = snapshot.handleBudget()->tryAcquire(required);
    if (admission)
    {
      headroom = std::move(admission.lease);
    }
  }
  return dedup::revalidateAuthorizedPathLocator(path, snapshot, headroom, observer, testingHooks);
}

#ifdef Q_OS_WIN
qsizetype currentProcessHandleCount()
{
  DWORD count = 0;
  return GetProcessHandleCount(GetCurrentProcess(), &count) != FALSE ? static_cast<qsizetype>(count)
                                                                     : qsizetype{-1};
}

[[nodiscard]] std::optional<bool> currentProcessIsLocalSystem(DWORD& nativeError)
{
  nativeError = ERROR_SUCCESS;
  HANDLE token = nullptr;
  if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE)
  {
    nativeError = ::GetLastError();
    return std::nullopt;
  }

  DWORD tokenBytes = 0;
  static_cast<void>(::GetTokenInformation(token, TokenUser, nullptr, 0, &tokenBytes));
  if (tokenBytes == 0)
  {
    nativeError = ::GetLastError();
    static_cast<void>(::CloseHandle(token));
    return std::nullopt;
  }
  std::vector<std::max_align_t> tokenStorage(
    (tokenBytes + sizeof(std::max_align_t) - 1U) / sizeof(std::max_align_t));
  if (
    ::GetTokenInformation(token, TokenUser, tokenStorage.data(), tokenBytes, &tokenBytes) == FALSE)
  {
    nativeError = ::GetLastError();
    static_cast<void>(::CloseHandle(token));
    return std::nullopt;
  }
  static_cast<void>(::CloseHandle(token));

  std::vector<std::max_align_t> systemSidStorage(
    (SECURITY_MAX_SID_SIZE + sizeof(std::max_align_t) - 1U) / sizeof(std::max_align_t));
  DWORD systemSidBytes = SECURITY_MAX_SID_SIZE;
  if (
    ::CreateWellKnownSid(WinLocalSystemSid, nullptr, systemSidStorage.data(), &systemSidBytes)
    == FALSE)
  {
    nativeError = ::GetLastError();
    return std::nullopt;
  }
  const auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(tokenStorage.data());
  return ::EqualSid(tokenUser->User.Sid, systemSidStorage.data()) != FALSE;
}

class ScopedDosDriveAlias final
{
public:
  ScopedDosDriveAlias(const ScopedDosDriveAlias&) = delete;
  ScopedDosDriveAlias& operator=(const ScopedDosDriveAlias&) = delete;

  ScopedDosDriveAlias(ScopedDosDriveAlias&& other) noexcept
    : m_deviceName(std::move(other.m_deviceName)), m_rawTarget(std::move(other.m_rawTarget))
  {
    other.m_deviceName.clear();
    other.m_rawTarget.clear();
  }

  ScopedDosDriveAlias& operator=(ScopedDosDriveAlias&&) = delete;

  ~ScopedDosDriveAlias()
  {
    static_cast<void>(remove());
  }

  [[nodiscard]] static std::optional<ScopedDosDriveAlias>
    create(const QString& targetDirectory, DWORD& nativeError)
  {
    nativeError = ERROR_SUCCESS;
    const QString nativeTarget =
      QDir::toNativeSeparators(QFileInfo(targetDirectory).absoluteFilePath());
    const QString rawTarget = QStringLiteral("\\??\\") + nativeTarget;
    DWORD lastError = ERROR_FILE_NOT_FOUND;

    for (wchar_t letter = L'Z'; letter >= L'D'; --letter)
    {
      const QString deviceName = QString(QChar(letter)) + u':';
      std::array<wchar_t, 2> existing{};
      if (
        ::QueryDosDeviceW(
          reinterpret_cast<LPCWSTR>(deviceName.utf16()),
          existing.data(),
          static_cast<DWORD>(existing.size()))
        != 0U)
      {
        continue;
      }
      const DWORD queryError = ::GetLastError();
      if (queryError != ERROR_FILE_NOT_FOUND && queryError != ERROR_PATH_NOT_FOUND)
      {
        lastError = queryError;
        continue;
      }

      constexpr DWORD kCreateFlags = DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM;
      if (
        ::DefineDosDeviceW(
          kCreateFlags,
          reinterpret_cast<LPCWSTR>(deviceName.utf16()),
          reinterpret_cast<LPCWSTR>(rawTarget.utf16()))
        != FALSE)
      {
        std::vector<wchar_t> mapping(1024);
        const DWORD mappingLength = ::QueryDosDeviceW(
          reinterpret_cast<LPCWSTR>(deviceName.utf16()),
          mapping.data(),
          static_cast<DWORD>(mapping.size()));
        if (
          mappingLength != 0U
          && QString::fromWCharArray(mapping.data()).compare(rawTarget, Qt::CaseInsensitive) == 0)
        {
          return ScopedDosDriveAlias(deviceName, rawTarget);
        }
        lastError = mappingLength == 0U ? ::GetLastError() : ERROR_INVALID_DATA;
        constexpr DWORD kRemoveFlags = DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE
                                       | DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM;
        static_cast<void>(::DefineDosDeviceW(
          kRemoveFlags,
          reinterpret_cast<LPCWSTR>(deviceName.utf16()),
          reinterpret_cast<LPCWSTR>(rawTarget.utf16())));
        continue;
      }
      lastError = ::GetLastError();
    }
    nativeError = lastError;
    return std::nullopt;
  }

  [[nodiscard]] QString rootPath() const
  {
    return m_deviceName + u'\\';
  }

  [[nodiscard]] bool remove() noexcept
  {
    if (m_deviceName.isEmpty())
    {
      return true;
    }
    constexpr DWORD kRemoveFlags = DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE
                                   | DDD_RAW_TARGET_PATH | DDD_NO_BROADCAST_SYSTEM;
    const bool removed = ::DefineDosDeviceW(
                           kRemoveFlags,
                           reinterpret_cast<LPCWSTR>(m_deviceName.utf16()),
                           reinterpret_cast<LPCWSTR>(m_rawTarget.utf16()))
                         != FALSE;
    if (removed)
    {
      m_deviceName.clear();
      m_rawTarget.clear();
    }
    return removed;
  }

private:
  ScopedDosDriveAlias(QString deviceName, QString rawTarget)
    : m_deviceName(std::move(deviceName)), m_rawTarget(std::move(rawTarget))
  {}

  QString m_deviceName;
  QString m_rawTarget;
};

bool queryLegacyFileInformationForTest(
  const std::uintptr_t handle, dedup::LegacyFileInformation& result, std::uint32_t& error)
{
  BY_HANDLE_FILE_INFORMATION information{};
  if (!GetFileInformationByHandle(reinterpret_cast<HANDLE>(handle), &information))
  {
    error = GetLastError();
    return false;
  }
  result.attributes = static_cast<dedup::FileAttributes>(information.dwFileAttributes);
  result.volumeSerial = static_cast<dedup::VolumeSerial>(information.dwVolumeSerialNumber);
  result.fileId = (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32U)
                  | static_cast<std::uint64_t>(information.nFileIndexLow);
  error = ERROR_SUCCESS;
  return true;
}

enum class JunctionCreationStatus
{
  Created,
  UnsupportedFilesystem,
  Failed,
};

class ScopedDirectoryJunction final
{
public:
  ScopedDirectoryJunction(QString path, QTemporaryDir* owner)
    : m_path(std::move(path)), m_owner(owner)
  {
  }

  ~ScopedDirectoryJunction()
  {
    if (m_path.isEmpty())
    {
      return;
    }
    const QString nativePath = QDir::toNativeSeparators(m_path);
    if (RemoveDirectoryW(reinterpret_cast<LPCWSTR>(nativePath.utf16())) == FALSE
        && m_owner != nullptr)
    {
      // A live junction must never reach QTemporaryDir's recursive cleanup.
      // Retain the harmless test directory if Windows refuses the unlink.
      m_owner->setAutoRemove(false);
    }
  }

  ScopedDirectoryJunction(const ScopedDirectoryJunction&) = delete;
  ScopedDirectoryJunction& operator=(const ScopedDirectoryJunction&) = delete;

private:
  QString m_path;
  QTemporaryDir* m_owner{nullptr};
};

JunctionCreationStatus
  createDirectoryJunction(const QString& target, const QString& junction, DWORD* nativeError)
{
  if (nativeError != nullptr)
  {
    *nativeError = ERROR_SUCCESS;
  }
  if (!QDir().mkpath(junction))
  {
    return JunctionCreationStatus::Failed;
  }
  const QString nativeJunction = QDir::toNativeSeparators(junction);
  const HANDLE handle = CreateFileW(
    reinterpret_cast<LPCWSTR>(nativeJunction.utf16()),
    GENERIC_WRITE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    OPEN_EXISTING,
    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
    nullptr);
  if (handle == INVALID_HANDLE_VALUE)
  {
    if (nativeError != nullptr)
    {
      *nativeError = GetLastError();
    }
    return JunctionCreationStatus::Failed;
  }

  const std::wstring printName = QDir::toNativeSeparators(target).toStdWString();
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
  const bool created = DeviceIoControl(
                         handle,
                         FSCTL_SET_REPARSE_POINT,
                         data,
                         static_cast<DWORD>(totalBytes),
                         nullptr,
                         0U,
                         &returned,
                         nullptr)
                       != FALSE;
  const DWORD error = created ? ERROR_SUCCESS : GetLastError();
  static_cast<void>(CloseHandle(handle));
  if (created)
  {
    return JunctionCreationStatus::Created;
  }
  if (nativeError != nullptr)
  {
    *nativeError = error;
  }
  return error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION
             || error == ERROR_REPARSE_TAG_INVALID
           ? JunctionCreationStatus::UnsupportedFilesystem
           : JunctionCreationStatus::Failed;
}
#endif

}  // namespace

class ScopeAuthorizationTests final : public QObject
{
  Q_OBJECT

private slots:
  void authorizesDirectoriesAndPreservesLocators();
  void boundedAuthorizationPreCancelledStartsNoWorker();
  void boundedAuthorizationCooperativeCancellationIsAtomic();
  void boundedAuthorizationDeadlineIsPlanWide();
  void boundedAuthorizationRejectsConcurrentCaller();
  void boundedAuthorizationZeroOrNegativeTimeoutStartsNoWorker();
  void boundedAuthorizationClampsMaximumDeadline();
  void boundedAuthorizationNonCooperativeWorkerIsQuarantinedAndReaped();
  void boundedAuthorizationHookExceptionFailsClosed();
  void boundedScopeRevalidationMatchesAndReleasesTemporaryHandles();
  void boundedScopeRevalidationRejectsRootReplacement();
  void boundedScopeRevalidationCancellationIsBoundedAndQuarantines();
  void scanVolumePlanUsesOnlyAuthorizedIncludedScopes();
  void scanVolumePlanCoalescesDosDriveAliasWithHandleBoundTopology();
  void topologyClassificationFallsBackToResolvedPhysicalDrive();
  void topologyProbeCancellationOwnsExactHandleLeaseAndFallsBack();
  void topologySynchronousMetadataCancellationOwnsDuplicateHandleLease();
  void topologyNonCooperativeMetadataQuarantineIsBoundedAndRetainsLease();
  void topologyWorkerStartFailureQuarantinesOwnedHandleWithoutCallerCleanup();
  void topologyProbeQuarantineIsBoundedAndRetainsEventLease();
  void topologyProbeDefaultDeadlineIsPlanWideAndConservative();
  void handleBudgetLeaseSplitsRetainExactOwnership();
  void handleBudgetExhaustionOpensNoScopeRoots();
  void handleBudgetAdmissionIsIsolatedPerScope();
  void boundedMultiScopeHandleAdmissionDoesNotWaitOnItsOwnLeases();
  void quarantinesInvalidAndMissingLocators();
  void quarantinesRegularFiles();
  void quarantinesDirectoryReparsePoints();
  void quarantinesJunctionScopeToApplicationDirectory();
  void quarantinesIntrinsicProtectedRootScope();
  void physicalIdentityIsAuthoritative();
  void snapshotRetainsAuthorizedRootHandleAcrossReplacement();
  void authorizedPathRetainsSnapshotLeaseUntilPathCloses();
  void directoryProofReusesParentWithoutAuthorizingAReplacementNamespace();
  void opensChildrenRelativeToAuthorizedRootAndRejectsReparseAncestors();
  void coherentReadSnapshotDetectsMutation();
  void locatorBindingRejectsFileReplacement();
  void locatorBindingRejectsScopeAncestorReplacement();
  void locatorBindingRejectsRelativeAncestorReplacement();
  void pathRevalidationRejectsRootSwapAfterInitialProof();
  void pathRevalidationRejectsContentMutationAfterFinalRootProof();
  void mutationOpenRejectsRootSwapAfterPathProof();
  void mutationOpenRejectsPreviouslyReplacedRoot();
  void authorizationEpochRejectsMixedSnapshots();
  void derivesLocatorAndRejectsUnrelatedAbsolutePath();
  void rejectsUnsafeAbsoluteAndRelativeIdentitySyntax();
  void trailingSeparatorRequiresDirectory();
  void unsupportedCaseInfoFallsBackOnlyOnInsensitiveVolume();
  void legacyMetadataFallbackUsesFixedDriveCapabilityAndCannotOpenById();
  void localFixedDriveWithoutReparseSupportIsRecycleCapable();
  void legacyMetadataFallbackRejectsUnsafeFailures();
  void remoteLocatorsAreScanOnly();
  void localFileStateForCacheProbeHandlesLongPathsAndReparsePoints();
};

void ScopeAuthorizationTests::handleBudgetLeaseSplitsRetainExactOwnership()
{
  dedup::OperationHandleBudget budget(0, 16);
  dedup::OperationHandleBudget otherBudget(0, 16);
  auto admission = budget.tryAcquire(7);
  QVERIFY(admission);
  QVERIFY(admission.lease.belongsTo(budget));
  QVERIFY(!admission.lease.belongsTo(otherBudget));

  dedup::OperationHandleBudget::Lease exact = admission.lease.splitOff(3);
  QVERIFY(exact);
  QCOMPARE(exact.count(), qsizetype{3});
  QCOMPARE(admission.lease.count(), qsizetype{4});
  QVERIFY(exact.belongsTo(budget));
  QCOMPARE(budget.telemetry().liveHandles, qsizetype{7});

  const auto invalid = admission.lease.splitOff(5);
  QVERIFY(!invalid);
  QCOMPARE(admission.lease.count(), qsizetype{4});
  QCOMPARE(budget.telemetry().liveHandles, qsizetype{7});

  exact.release();
  QCOMPARE(budget.telemetry().liveHandles, qsizetype{4});
  admission.lease.release();
  QCOMPARE(budget.telemetry().liveHandles, qsizetype{0});
}

void ScopeAuthorizationTests::handleBudgetExhaustionOpensNoScopeRoots()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  QVERIFY(QDir(root.path()).mkpath(QStringLiteral("scope")));
  const QString scope = QDir(root.path()).filePath(QStringLiteral("scope"));
  const qsizetype baselineHandles = currentProcessHandleCount();
  QVERIFY(baselineHandles >= 0);
  auto budget = std::make_shared<dedup::OperationHandleBudget>(0, 1);

  const dedup::ScopeAuthorizationResult result =
    dedup::authorizePersistedScopes({scope}, {}, 0, budget);

  QVERIFY(!result.allAuthorized());
  QVERIFY(result.authorizedScopes().empty());
  QCOMPARE(currentProcessHandleCount(), baselineHandles);
  const dedup::OperationHandleBudget::Telemetry telemetry = budget->telemetry();
  QCOMPARE(telemetry.liveHandles, qsizetype{0});
  QCOMPARE(telemetry.peakLiveHandles, qsizetype{0});
#else
  QSKIP("Native-handle scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::handleBudgetAdmissionIsIsolatedPerScope()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString healthy = QDir(root.path()).filePath(QStringLiteral("healthy"));
  QVERIFY(QDir().mkpath(healthy));

  const qsizetype healthyReservation = dedup::absolutePathHandleReservation(healthy);
  QVERIFY(healthyReservation > 0);
  const QString oversized =
    QDir(healthy).filePath(QStringLiteral("unadmittable-parent/unadmittable-child"));
  QVERIFY(dedup::absolutePathHandleReservation(oversized) > healthyReservation);

  auto budget = std::make_shared<dedup::OperationHandleBudget>(qsizetype{0}, healthyReservation);
  const dedup::OperationHandleBudget::Telemetry baseline = budget->telemetry();
  dedup::ScopeAuthorizationResult result =
    dedup::authorizePersistedScopes(QStringList{oversized, healthy}, {}, 0, budget);

  QVERIFY(!result.allAuthorized());
  QCOMPARE(result.quarantinedScopes.size(), 1);
  QCOMPARE(result.quarantinedScopes.constFirst().locator, oversized);
  QCOMPARE(
    result.quarantinedScopes.constFirst().reason, dedup::ScopeQuarantineReason::IdentityFailure);
  QVERIFY(!result.quarantinedScopes.constFirst().identityError.has_value());
  QCOMPARE(result.authorizedScopes().size(), std::size_t{1});
  QCOMPARE(result.authorizedScopes().front().locator(), healthy);
  QVERIFY(result.authorizedScopes().front().openedScope().handle.valid());

  const qsizetype exactHandles =
    dedup::nativeHandleCount(result.authorizedScopes().front().openedScope());
  QVERIFY(exactHandles > 0);
  QVERIFY(result.snapshot != nullptr);
  QCOMPARE(result.snapshot->handleBudget(), budget);
  QCOMPARE(result.snapshot->retainedHandleReservation(), exactHandles);

  const dedup::OperationHandleBudget::Telemetry retained = budget->telemetry();
  QCOMPARE(retained.limit, healthyReservation);
  QCOMPARE(retained.retainedHandles, baseline.retainedHandles);
  QCOMPARE(retained.liveHandles, baseline.liveHandles + exactHandles);
  QCOMPARE(retained.peakLiveHandles, baseline.liveHandles + healthyReservation);
  QCOMPARE(retained.totalAcquisitions, baseline.totalAcquisitions + 1U);
  QCOMPARE(retained.oversizedRequests, baseline.oversizedRequests + 1U);
  QCOMPARE(retained.wouldBlockAcquisitions, baseline.wouldBlockAcquisitions);

  result.snapshot.reset();
  const dedup::OperationHandleBudget::Telemetry released = budget->telemetry();
  QCOMPARE(released.liveHandles, baseline.liveHandles);
  QCOMPARE(released.totalReleases, retained.totalReleases + 1U);
#else
  QSKIP("Native-handle scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedMultiScopeHandleAdmissionDoesNotWaitOnItsOwnLeases()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString first = QDir(root.path()).filePath(QStringLiteral("first"));
  const QString second = QDir(root.path()).filePath(QStringLiteral("second"));
  QVERIFY(QDir().mkpath(first));
  QVERIFY(QDir().mkpath(second));

  const qsizetype firstReservation = dedup::absolutePathHandleReservation(first);
  const qsizetype secondReservation = dedup::absolutePathHandleReservation(second);
  QCOMPARE(firstReservation, secondReservation);
  QVERIFY(firstReservation > 0);
  auto budget = std::make_shared<dedup::OperationHandleBudget>(qsizetype{0}, firstReservation);

  dedup::ScopeAuthorizationOptions options;
  QElapsedTimer elapsed;
  elapsed.start();
  dedup::ScopeAuthorizationResult result = dedup::authorizePersistedScopes(
    std::move(options), QStringList{first, second}, {}, 739U, budget);

  QCOMPARE(result.completion, dedup::ScopeAuthorizationCompletion::Completed);
  QVERIFY2(
    elapsed.elapsed() < 250,
    qPrintable(
      QStringLiteral("Bounded multi-scope admission waited %1 ms on its own retained lease.")
        .arg(elapsed.elapsed())));
  QCOMPARE(result.authorizedScopes().size(), std::size_t{1});
  QCOMPARE(result.authorizedScopes().front().locator(), first);
  QCOMPARE(result.quarantinedScopes.size(), qsizetype{1});
  QCOMPARE(result.quarantinedScopes.constFirst().locator, second);
  QCOMPARE(
    result.quarantinedScopes.constFirst().reason, dedup::ScopeQuarantineReason::IdentityFailure);
  QCOMPARE(budget->telemetry().waitingAcquisitions, qsizetype{0});
  QVERIFY(budget->telemetry().wouldBlockAcquisitions > 0);

  result.snapshot.reset();
  QCOMPARE(budget->telemetry().liveHandles, qsizetype{0});
#else
  QSKIP("Bounded multi-scope native-handle admission is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedAuthorizationPreCancelledStartsNoWorker()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));

  for (const bool useAtomicToken : {false, true})
  {
    const auto budget = std::make_shared<dedup::OperationHandleBudget>();
    const dedup::OperationHandleBudget::Telemetry before = budget->telemetry();
    const auto hookCalls = std::make_shared<std::atomic_int>(0);
    std::stop_source stopSource;
    const auto cancellationToken = std::make_shared<std::atomic_bool>(useAtomicToken);
    if (!useAtomicToken)
    {
      stopSource.request_stop();
    }

    dedup::ScopeAuthorizationOptions options;
    options.stopToken = stopSource.get_token();
    options.cancellationToken = cancellationToken;
    options.beforeNativeOpenForTesting =
      [hookCalls](const dedup::ScopeAuthorizationNativeOpenContext&) {
        hookCalls->fetch_add(1, std::memory_order_relaxed);
      };
    const dedup::ScopeAuthorizationResult result =
      dedup::authorizePersistedScopes(std::move(options), QStringList{scopePath}, {}, 701U, budget);

    QCOMPARE(result.completion, dedup::ScopeAuthorizationCompletion::Cancelled);
    QVERIFY(!result.snapshot);
    QVERIFY(!result.workerQuarantined);
    QVERIFY(!result.allAuthorized());
    QCOMPARE(hookCalls->load(std::memory_order_relaxed), 0);
    const dedup::OperationHandleBudget::Telemetry after = budget->telemetry();
    QCOMPARE(after.liveHandles, before.liveHandles);
    QCOMPARE(after.totalAcquisitions, before.totalAcquisitions);
    QCOMPARE(after.totalReleases, before.totalReleases);
  }
#else
  QSKIP("Bounded native scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedAuthorizationCooperativeCancellationIsAtomic()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));

  for (const bool useAtomicToken : {false, true})
  {
    const auto budget = std::make_shared<dedup::OperationHandleBudget>();
    const dedup::OperationHandleBudget::Telemetry before = budget->telemetry();
    const auto latch = std::make_shared<AuthorizationHookLatch>();
    std::stop_source stopSource;
    const auto cancellationToken = std::make_shared<std::atomic_bool>(false);

    dedup::ScopeAuthorizationOptions options;
    options.stopToken = stopSource.get_token();
    options.cancellationToken = cancellationToken;
    options.beforeNativeOpenForTesting =
      [latch](const dedup::ScopeAuthorizationNativeOpenContext& context) {
        std::unique_lock lock(latch->mutex);
        latch->entered = true;
        latch->condition.notify_all();
        std::stop_callback stopWake(
          context.stopToken, [latch]() { latch->condition.notify_all(); });
        latch->condition.wait(
          lock, [&]() { return latch->release || context.stopToken.stop_requested(); });
      };

    std::future<dedup::ScopeAuthorizationResult> future =
      std::async(std::launch::async, [options = std::move(options), scopePath, budget]() mutable {
        return dedup::authorizePersistedScopes(
          std::move(options), QStringList{scopePath}, {}, 703U, budget);
      });
    AuthorizationHookCleanup cleanup(latch);
    {
      std::unique_lock lock(latch->mutex);
      QVERIFY2(
        latch->condition.wait_for(lock, 2s, [&]() { return latch->entered; }),
        "The bounded authorization hook was not reached.");
    }

    const auto cancellationStarted = std::chrono::steady_clock::now();
    if (useAtomicToken)
    {
      cancellationToken->store(true, std::memory_order_release);
    }
    else
    {
      stopSource.request_stop();
    }
    const bool ready = future.wait_for(500ms) == std::future_status::ready;
    if (!ready)
    {
      releaseAuthorizationHook(latch);
    }
    QVERIFY2(ready, "Cooperative scope authorization cancellation exceeded 500 ms.");
    const dedup::ScopeAuthorizationResult result = future.get();
    QVERIFY(std::chrono::steady_clock::now() - cancellationStarted < 500ms);
    QCOMPARE(result.completion, dedup::ScopeAuthorizationCompletion::Cancelled);
    QVERIFY(!result.snapshot);
    QVERIFY(!result.workerQuarantined);
    const dedup::OperationHandleBudget::Telemetry after = budget->telemetry();
    QCOMPARE(after.liveHandles, before.liveHandles);
    QCOMPARE(after.totalAcquisitions, before.totalAcquisitions + 1U);
    QCOMPARE(after.totalReleases, before.totalReleases + 1U);
  }
#else
  QSKIP("Bounded native scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedAuthorizationDeadlineIsPlanWide()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString firstScope = QDir(temporary.path()).filePath(QStringLiteral("first"));
  const QString secondScope = QDir(temporary.path()).filePath(QStringLiteral("second"));
  QVERIFY(QDir().mkpath(firstScope));
  QVERIFY(QDir().mkpath(secondScope));

  const auto budget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::OperationHandleBudget::Telemetry before = budget->telemetry();
  const auto hookIndexes = std::make_shared<std::vector<qsizetype>>();
  dedup::ScopeAuthorizationOptions options;
  options.planTimeout = 60ms;
  options.beforeNativeOpenForTesting =
    [hookIndexes](const dedup::ScopeAuthorizationNativeOpenContext& context) {
      hookIndexes->push_back(context.scopeIndex);
      std::this_thread::sleep_until(context.deadline);
    };

  const auto started = std::chrono::steady_clock::now();
  const dedup::ScopeAuthorizationResult result = dedup::authorizePersistedScopes(
    std::move(options), QStringList{firstScope, secondScope}, {}, 713U, budget);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  QCOMPARE(result.completion, dedup::ScopeAuthorizationCompletion::DeadlineExceeded);
  QVERIFY(!result.snapshot);
  QVERIFY(!result.workerQuarantined);
  QVERIFY(elapsed < 500ms);
  QCOMPARE(hookIndexes->size(), std::size_t{1});
  QCOMPARE(hookIndexes->front(), qsizetype{0});
  const dedup::OperationHandleBudget::Telemetry after = budget->telemetry();
  QCOMPARE(after.liveHandles, before.liveHandles);
  QCOMPARE(after.totalAcquisitions, before.totalAcquisitions + 1U);
  QCOMPARE(after.totalReleases, before.totalReleases + 1U);
#else
  QSKIP("Bounded native scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedAuthorizationRejectsConcurrentCaller()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));

  const auto budget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::OperationHandleBudget::Telemetry before = budget->telemetry();
  const auto latch = std::make_shared<AuthorizationHookLatch>();
  std::stop_source stopSource;
  dedup::ScopeAuthorizationOptions options;
  options.stopToken = stopSource.get_token();
  options.beforeNativeOpenForTesting =
    [latch](const dedup::ScopeAuthorizationNativeOpenContext& context) {
      std::unique_lock lock(latch->mutex);
      latch->entered = true;
      latch->condition.notify_all();
      std::stop_callback stopWake(context.stopToken, [latch]() { latch->condition.notify_all(); });
      latch->condition.wait(
        lock, [&]() { return latch->release || context.stopToken.stop_requested(); });
    };
  std::future<dedup::ScopeAuthorizationResult> first =
    std::async(std::launch::async, [options = std::move(options), scopePath, budget]() mutable {
      return dedup::authorizePersistedScopes(
        std::move(options), QStringList{scopePath}, {}, 715U, budget);
    });
  AuthorizationHookCleanup cleanup(latch);
  {
    std::unique_lock lock(latch->mutex);
    QVERIFY2(
      latch->condition.wait_for(lock, 2s, [&]() { return latch->entered; }),
      "The first bounded authorization worker did not enter its hook.");
  }

  const auto secondHookCalls = std::make_shared<std::atomic_int>(0);
  dedup::ScopeAuthorizationOptions secondOptions;
  secondOptions.beforeNativeOpenForTesting =
    [secondHookCalls](const dedup::ScopeAuthorizationNativeOpenContext&) {
      secondHookCalls->fetch_add(1, std::memory_order_relaxed);
    };
  const auto secondStarted = std::chrono::steady_clock::now();
  const dedup::ScopeAuthorizationResult second = dedup::authorizePersistedScopes(
    std::move(secondOptions), QStringList{scopePath}, {}, 717U, budget);
  QVERIFY(std::chrono::steady_clock::now() - secondStarted < 500ms);
  QCOMPARE(second.completion, dedup::ScopeAuthorizationCompletion::WorkerOccupied);
  QVERIFY(!second.snapshot);
  QCOMPARE(secondHookCalls->load(std::memory_order_relaxed), 0);
  QCOMPARE(budget->telemetry().totalAcquisitions, before.totalAcquisitions + 1U);

  stopSource.request_stop();
  const bool ready = first.wait_for(500ms) == std::future_status::ready;
  if (!ready)
  {
    releaseAuthorizationHook(latch);
  }
  QVERIFY2(ready, "The admitted authorization worker did not cancel within 500 ms.");
  const dedup::ScopeAuthorizationResult firstResult = first.get();
  QCOMPARE(firstResult.completion, dedup::ScopeAuthorizationCompletion::Cancelled);
  QVERIFY(!firstResult.workerQuarantined);
  const dedup::OperationHandleBudget::Telemetry after = budget->telemetry();
  QCOMPARE(after.liveHandles, before.liveHandles);
  QCOMPARE(after.totalAcquisitions, before.totalAcquisitions + 1U);
  QCOMPARE(after.totalReleases, before.totalReleases + 1U);
#else
  QSKIP("Bounded native scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedAuthorizationZeroOrNegativeTimeoutStartsNoWorker()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));

  for (const std::chrono::milliseconds timeout : {0ms, -25ms})
  {
    const auto budget = std::make_shared<dedup::OperationHandleBudget>();
    const dedup::OperationHandleBudget::Telemetry before = budget->telemetry();
    const auto hookCalls = std::make_shared<std::atomic_int>(0);
    dedup::ScopeAuthorizationOptions options;
    options.planTimeout = timeout;
    options.beforeNativeOpenForTesting =
      [hookCalls](const dedup::ScopeAuthorizationNativeOpenContext&) {
        hookCalls->fetch_add(1, std::memory_order_relaxed);
      };
    const auto started = std::chrono::steady_clock::now();
    const dedup::ScopeAuthorizationResult result =
      dedup::authorizePersistedScopes(std::move(options), QStringList{scopePath}, {}, 719U, budget);
    QVERIFY(std::chrono::steady_clock::now() - started < 500ms);
    QCOMPARE(result.completion, dedup::ScopeAuthorizationCompletion::DeadlineExceeded);
    QVERIFY(!result.snapshot);
    QVERIFY(!result.workerQuarantined);
    QCOMPARE(hookCalls->load(std::memory_order_relaxed), 0);
    const dedup::OperationHandleBudget::Telemetry after = budget->telemetry();
    QCOMPARE(after.liveHandles, before.liveHandles);
    QCOMPARE(after.totalAcquisitions, before.totalAcquisitions);
    QCOMPARE(after.totalReleases, before.totalReleases);
  }
#else
  QSKIP("Bounded native scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedAuthorizationClampsMaximumDeadline()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));

  const auto budget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::OperationHandleBudget::Telemetry before = budget->telemetry();
  const auto observedDeadline =
    std::make_shared<std::optional<std::chrono::steady_clock::time_point>>();
  dedup::ScopeAuthorizationOptions options;
  options.planTimeout = 5s;
  options.beforeNativeOpenForTesting =
    [observedDeadline](const dedup::ScopeAuthorizationNativeOpenContext& context) {
      *observedDeadline = context.deadline;
      std::this_thread::sleep_until(context.deadline);
    };

  const auto started = std::chrono::steady_clock::now();
  const dedup::ScopeAuthorizationResult result =
    dedup::authorizePersistedScopes(std::move(options), QStringList{scopePath}, {}, 721U, budget);
  const auto finished = std::chrono::steady_clock::now();
  QVERIFY(observedDeadline->has_value());
  // Background callers may use the 2000 ms ceiling; the GUI default stays 400.
  QVERIFY(
    **observedDeadline
    <= started + dedup::ScopeAuthorizationOptions::MaximumBackgroundPlanTimeout + 25ms);
  QVERIFY(finished - started >= dedup::ScopeAuthorizationOptions::MaximumBackgroundPlanTimeout);
  // Hard return bound is the effective plan timeout plus 80 ms.
  QVERIFY(
    finished - started < dedup::ScopeAuthorizationOptions::MaximumBackgroundPlanTimeout + 100ms);
  QVERIFY(
    dedup::ScopeAuthorizationOptions{}.planTimeout
    == dedup::ScopeAuthorizationOptions::MaximumPlanTimeout);
  QCOMPARE(result.completion, dedup::ScopeAuthorizationCompletion::DeadlineExceeded);
  QVERIFY(!result.snapshot);
  QVERIFY(!result.workerQuarantined);
  const dedup::OperationHandleBudget::Telemetry after = budget->telemetry();
  QCOMPARE(after.liveHandles, before.liveHandles);
  QCOMPARE(after.totalAcquisitions, before.totalAcquisitions + 1U);
  QCOMPARE(after.totalReleases, before.totalReleases + 1U);
#else
  QSKIP("Bounded native scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedAuthorizationNonCooperativeWorkerIsQuarantinedAndReaped()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString firstScope = QDir(temporary.path()).filePath(QStringLiteral("first"));
  const QString blockedScope = QDir(temporary.path()).filePath(QStringLiteral("blocked"));
  QVERIFY(QDir().mkpath(firstScope));
  QVERIFY(QDir().mkpath(blockedScope));

  const auto budget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::OperationHandleBudget::Telemetry before = budget->telemetry();
  const auto latch = std::make_shared<AuthorizationHookLatch>();
  AuthorizationHookCleanup cleanup(latch);

  dedup::ScopeAuthorizationOptions options;
  options.planTimeout = 50ms;
  options.beforeNativeOpenForTesting =
    [latch](const dedup::ScopeAuthorizationNativeOpenContext& context) {
      if (context.scopeIndex == 0)
      {
        return;
      }
      std::unique_lock lock(latch->mutex);
      latch->entered = true;
      latch->condition.notify_all();
      latch->condition.wait(lock, [&]() { return latch->release; });
    };

  const auto started = std::chrono::steady_clock::now();
  const dedup::ScopeAuthorizationResult timedOut = dedup::authorizePersistedScopes(
    std::move(options), QStringList{firstScope, blockedScope}, {}, 705U, budget);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  QCOMPARE(timedOut.completion, dedup::ScopeAuthorizationCompletion::DeadlineExceeded);
  QVERIFY(timedOut.workerQuarantined);
  QVERIFY(!timedOut.snapshot);
  QVERIFY(elapsed < 500ms);
  const dedup::OperationHandleBudget::Telemetry during = budget->telemetry();
  QVERIFY(during.liveHandles > before.liveHandles);
  QCOMPARE(during.totalAcquisitions, before.totalAcquisitions + 2U);
  QCOMPARE(during.totalReleases, before.totalReleases);

  const auto blockedHookCalls = std::make_shared<std::atomic_int>(0);
  dedup::ScopeAuthorizationOptions blockedOptions;
  blockedOptions.beforeNativeOpenForTesting =
    [blockedHookCalls](const dedup::ScopeAuthorizationNativeOpenContext&) {
      blockedHookCalls->fetch_add(1, std::memory_order_relaxed);
    };
  const dedup::ScopeAuthorizationResult blocked = dedup::authorizePersistedScopes(
    std::move(blockedOptions), QStringList{firstScope}, {}, 707U, budget);
  QCOMPARE(blocked.completion, dedup::ScopeAuthorizationCompletion::QuarantineOccupied);
  QVERIFY(!blocked.snapshot);
  QCOMPARE(blockedHookCalls->load(std::memory_order_relaxed), 0);
  const dedup::OperationHandleBudget::Telemetry stillBlocked = budget->telemetry();
  QCOMPARE(stillBlocked.totalAcquisitions, during.totalAcquisitions);
  QCOMPARE(stillBlocked.totalReleases, during.totalReleases);

  releaseAuthorizationHook(latch);
  dedup::ScopeAuthorizationResult recovered;
  for (int attempt = 0; attempt < 200; ++attempt)
  {
    dedup::ScopeAuthorizationOptions retryOptions;
    recovered = dedup::authorizePersistedScopes(
      std::move(retryOptions), QStringList{firstScope}, {}, 709U, budget);
    if (recovered.completion == dedup::ScopeAuthorizationCompletion::Completed)
    {
      break;
    }
    QCOMPARE(recovered.completion, dedup::ScopeAuthorizationCompletion::QuarantineOccupied);
    std::this_thread::sleep_for(2ms);
  }
  QCOMPARE(recovered.completion, dedup::ScopeAuthorizationCompletion::Completed);
  QVERIFY(recovered.allAuthorized());
  QVERIFY(recovered.snapshot);
  const qsizetype recoveredHandles = recovered.snapshot->retainedHandleReservation();
  QVERIFY(recoveredHandles > 0);
  const dedup::OperationHandleBudget::Telemetry afterReap = budget->telemetry();
  QCOMPARE(afterReap.liveHandles, before.liveHandles + recoveredHandles);
  QCOMPARE(afterReap.totalAcquisitions, before.totalAcquisitions + 3U);
  QCOMPARE(afterReap.totalReleases, before.totalReleases + 2U);
  recovered.snapshot.reset();
  QCOMPARE(budget->telemetry().liveHandles, before.liveHandles);
#else
  QSKIP("Bounded native scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedAuthorizationHookExceptionFailsClosed()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));
  const auto budget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::OperationHandleBudget::Telemetry before = budget->telemetry();

  dedup::ScopeAuthorizationOptions options;
  options.beforeNativeOpenForTesting = [](const dedup::ScopeAuthorizationNativeOpenContext&) {
    throw std::runtime_error("synthetic authorization hook failure");
  };
  const dedup::ScopeAuthorizationResult result =
    dedup::authorizePersistedScopes(std::move(options), QStringList{scopePath}, {}, 711U, budget);

  QCOMPARE(result.completion, dedup::ScopeAuthorizationCompletion::InternalFailure);
  QVERIFY(!result.snapshot);
  QVERIFY(!result.workerQuarantined);
  const dedup::OperationHandleBudget::Telemetry after = budget->telemetry();
  QCOMPARE(after.liveHandles, before.liveHandles);
  QCOMPARE(after.totalAcquisitions, before.totalAcquisitions + 1U);
  QCOMPARE(after.totalReleases, before.totalReleases + 1U);
#else
  QSKIP("Bounded native scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedScopeRevalidationMatchesAndReleasesTemporaryHandles()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));

  const auto budget = std::make_shared<dedup::OperationHandleBudget>();
  dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes(QStringList{scopePath}, {}, 733U, budget);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot);
  const dedup::OperationHandleBudget::Telemetry before = budget->telemetry();
  QCOMPARE(before.liveHandles, authorization.snapshot->retainedHandleReservation());

  const dedup::BoundedScopeRevalidationResult revalidated =
    dedup::revalidateAuthorizedScopeBounded({}, authorization.snapshot, 0);

  QCOMPARE(revalidated.completion, dedup::BoundedScopeRevalidationCompletion::Matches);
  QVERIFY(!revalidated.workerQuarantined);
  const dedup::OperationHandleBudget::Telemetry after = budget->telemetry();
  QCOMPARE(after.liveHandles, before.liveHandles);
  QCOMPARE(after.totalAcquisitions, before.totalAcquisitions + 1U);
  QCOMPARE(after.totalReleases, before.totalReleases + 1U);
#else
  QSKIP("Bounded native scope revalidation is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedScopeRevalidationRejectsRootReplacement()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("scope"));
  const QString movedScope = QDir(temporary.path()).filePath(QStringLiteral("scope-moved"));
  QVERIFY(QDir().mkpath(scopePath));

  const auto budget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes(QStringList{scopePath}, {}, 735U, budget);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot);
  const qsizetype retainedHandles = budget->telemetry().liveHandles;

  const QString nativeScope = QDir::toNativeSeparators(scopePath);
  const QString nativeMovedScope = QDir::toNativeSeparators(movedScope);
  QVERIFY(MoveFileExW(
    reinterpret_cast<LPCWSTR>(nativeScope.utf16()),
    reinterpret_cast<LPCWSTR>(nativeMovedScope.utf16()),
    MOVEFILE_WRITE_THROUGH));
  QVERIFY(QDir().mkpath(scopePath));

  const dedup::BoundedScopeRevalidationResult revalidated =
    dedup::revalidateAuthorizedScopeBounded({}, authorization.snapshot, 0);

  QCOMPARE(revalidated.completion, dedup::BoundedScopeRevalidationCompletion::Changed);
  QVERIFY(!revalidated.workerQuarantined);
  QCOMPARE(budget->telemetry().liveHandles, retainedHandles);
#else
  QSKIP("Bounded native scope revalidation is Windows-only.");
#endif
}

void ScopeAuthorizationTests::boundedScopeRevalidationCancellationIsBoundedAndQuarantines()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("scope"));
  QVERIFY(QDir().mkpath(scopePath));

  const auto budget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes(QStringList{scopePath}, {}, 737U, budget);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot);
  const qsizetype retainedHandles = budget->telemetry().liveHandles;
  const auto latch = std::make_shared<AuthorizationHookLatch>();
  {
    const auto cancellation = std::make_shared<std::atomic_bool>(false);
    dedup::ScopeAuthorizationOptions options;
    options.cancellationToken = cancellation;
    options.beforeNativeOpenForTesting =
      [latch](const dedup::ScopeAuthorizationNativeOpenContext&) {
        std::unique_lock lock(latch->mutex);
        latch->entered = true;
        latch->condition.notify_all();
        latch->condition.wait(lock, [&]() { return latch->release; });
      };

    auto future = std::async(
      std::launch::async,
      [options = std::move(options), snapshot = authorization.snapshot]() mutable {
        return dedup::revalidateAuthorizedScopeBounded(std::move(options), snapshot, 0);
      });
    // Declared after the future so failure paths release the worker hook
    // before the future destructor joins its caller thread.
    AuthorizationHookCleanup cleanup(latch);
    {
      std::unique_lock lock(latch->mutex);
      QVERIFY2(
        latch->condition.wait_for(lock, 2s, [&]() { return latch->entered; }),
        "The bounded revalidation worker did not enter its native-open seam.");
    }
    const auto cancellationStarted = std::chrono::steady_clock::now();
    cancellation->store(true, std::memory_order_release);
    const dedup::BoundedScopeRevalidationResult cancelled = future.get();
    const auto cancellationElapsed = std::chrono::steady_clock::now() - cancellationStarted;

    QCOMPARE(cancelled.completion, dedup::BoundedScopeRevalidationCompletion::Cancelled);
    QVERIFY(cancelled.workerQuarantined);
    QVERIFY(cancellationElapsed < 500ms);
    QVERIFY(budget->telemetry().liveHandles > retainedHandles);
  }
  QCOMPARE(budget->telemetry().liveHandles, retainedHandles);
#else
  QSKIP("Bounded native scope revalidation is Windows-only.");
#endif
}

void ScopeAuthorizationTests::authorizesDirectoriesAndPreservesLocators()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  QVERIFY(QDir(root.path()).mkpath(QStringLiteral("included")));
  QVERIFY(QDir(root.path()).mkpath(QStringLiteral("excluded")));

  const QString included = QDir(root.path()).filePath(QStringLiteral("included"));
  const QString excluded = QDir(root.path()).filePath(QStringLiteral("excluded"));
  const dedup::ScopeAuthorizationResult result =
    dedup::authorizePersistedScopes({included}, {excluded});

  QVERIFY(result.allAuthorized());
  QCOMPARE(result.authorizedScopes().size(), 2U);
  QCOMPARE(result.authorizedScopes().at(0).kind(), dedup::PersistedScopeKind::Included);
  QCOMPARE(result.authorizedScopes().at(0).locator(), included);
  QCOMPARE(result.authorizedScopes().at(1).kind(), dedup::PersistedScopeKind::Excluded);
  QCOMPARE(result.authorizedScopes().at(1).locator(), excluded);

  const auto inspectedIncluded = dedup::inspectPhysicalFile(dedup::nativePath(included));
  QVERIFY(inspectedIncluded.has_value());
  QVERIFY(
    dedup::samePhysicalFile(
      result.authorizedScopes().at(0).identity(), inspectedIncluded->identity));
  QVERIFY(!result.authorizedScopes().at(0).identity().finalNormalizedPath.empty());
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::quarantinesIntrinsicProtectedRootScope()
{
#ifdef Q_OS_WIN
  wchar_t windowsDirectory[MAX_PATH]{};
  const UINT length = GetWindowsDirectoryW(windowsDirectory, MAX_PATH);
  QVERIFY(length > 0U);
  QVERIFY(length < MAX_PATH);
  const QString windowsPath = QString::fromWCharArray(windowsDirectory, static_cast<int>(length));

  const dedup::ScopeAuthorizationResult protectedResult =
    dedup::authorizePersistedScopes(QVector<dedup::PersistedScope>{
      {dedup::PersistedScopeKind::Included, windowsPath},
    });
  QVERIFY(!protectedResult.allAuthorized());
  QCOMPARE(protectedResult.quarantinedScopes.size(), qsizetype{1});
  QCOMPARE(
    protectedResult.quarantinedScopes.constFirst().reason,
    dedup::ScopeQuarantineReason::IntrinsicProtectedPath);
  QVERIFY(
    protectedResult.quarantinedScopes.constFirst().detail.contains(
      QStringLiteral("protected by the application safety policy")));

  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString nestedLookalike = QDir(root.path()).filePath(QStringLiteral("Windows"));
  QVERIFY(QDir().mkpath(nestedLookalike));
  const dedup::ScopeAuthorizationResult nestedResult =
    dedup::authorizePersistedScopes(QVector<dedup::PersistedScope>{
      {dedup::PersistedScopeKind::Included, nestedLookalike},
    });
  QVERIFY(nestedResult.allAuthorized());
#else
  QSKIP("Intrinsic Windows root protection is Windows-only.");
#endif
}

void ScopeAuthorizationTests::scanVolumePlanUsesOnlyAuthorizedIncludedScopes()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  QVERIFY(QDir(root.path()).mkpath(QStringLiteral("included")));
  QVERIFY(QDir(root.path()).mkpath(QStringLiteral("excluded")));
  QVERIFY(QDir(root.path()).mkpath(QStringLiteral("unrelated-disabled")));

  const QString included = QDir(root.path()).filePath(QStringLiteral("included"));
  const QString excluded = QDir(root.path()).filePath(QStringLiteral("excluded"));
  const QString unavailable = QDir(root.path()).filePath(QStringLiteral("unavailable"));

  // AppController removes disabled scopes before authorization. This fixture
  // therefore models the exact scheduler boundary: one enabled Included root,
  // one enabled Excluded root, and one enabled but unavailable Included root.
  const dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{
      {dedup::PersistedScopeKind::Included, included},
      {dedup::PersistedScopeKind::Excluded, excluded},
      {dedup::PersistedScopeKind::Included, unavailable},
    });
  QVERIFY(authorization.snapshot);
  QCOMPARE(authorization.authorizedScopes().size(), std::size_t{2});
  QCOMPARE(authorization.quarantinedScopes.size(), qsizetype{1});

  const dedup::ScanVolumePlan plan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot);
  QCOMPARE(plan.devices().size(), qsizetype{1});
  QVERIFY(plan.deviceSlotForScope(0) >= 0);
  QCOMPARE(plan.deviceSlotForScope(1), qsizetype{-1});
  QCOMPARE(plan.deviceSlotForScope(2), qsizetype{-1});
  QCOMPARE(plan.devices().constFirst().scopeIndexes, QVector<qsizetype>{0});

  const dedup::ScopeAuthorizationResult excludedOnly = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{
      {dedup::PersistedScopeKind::Excluded, excluded},
    });
  QVERIFY(excludedOnly.allAuthorized());
  QVERIFY(excludedOnly.snapshot);
  QVERIFY(dedup::ScanVolumePlan::fromAuthorization(*excludedOnly.snapshot).empty());

  const dedup::ScopeAuthorizationResult unavailableOnly = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{
      {dedup::PersistedScopeKind::Included, unavailable},
    });
  QVERIFY(!unavailableOnly.allAuthorized());
  QVERIFY(unavailableOnly.snapshot);
  QVERIFY(dedup::ScanVolumePlan::fromAuthorization(*unavailableOnly.snapshot).empty());
#else
  QSKIP("Handle-derived scheduler topology is Windows-only.");
#endif
}

void ScopeAuthorizationTests::scanVolumePlanCoalescesDosDriveAliasWithHandleBoundTopology()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QTemporaryDir outside;
  QVERIFY(root.isValid());
  QVERIFY(outside.isValid());

  const QString reparseChild = QDir(root.path()).filePath(QStringLiteral("reparse-child"));
  DWORD junctionError = ERROR_SUCCESS;
  QCOMPARE(
    createDirectoryJunction(outside.path(), reparseChild, &junctionError),
    JunctionCreationStatus::Created);
  const QString excluded = QDir(root.path()).filePath(QStringLiteral("excluded"));
  QVERIFY(QDir().mkpath(excluded));

  DWORD tokenError = ERROR_SUCCESS;
  const std::optional<bool> localSystem = currentProcessIsLocalSystem(tokenError);
  if (!localSystem)
  {
    QSKIP(qPrintable(QStringLiteral("The process token could not be classified (Win32 error %1).")
                       .arg(tokenError)));
  }
  if (*localSystem)
  {
    QSKIP("A DOS drive alias would be global under LocalSystem, so this fixture is not run.");
  }

  DWORD aliasError = ERROR_SUCCESS;
  std::optional<ScopedDosDriveAlias> alias = ScopedDosDriveAlias::create(root.path(), aliasError);
  if (!alias)
  {
    QSKIP(qPrintable(
      QStringLiteral("A user-scoped DOS drive alias could not be created (Win32 error %1).")
        .arg(aliasError)));
  }

  const QString aliasRoot = alias->rootPath();
  const DWORD aliasAttributes = ::GetFileAttributesW(reinterpret_cast<LPCWSTR>(aliasRoot.utf16()));
  if (
    aliasAttributes == INVALID_FILE_ATTRIBUTES
    || (aliasAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U)
  {
    const DWORD attributeError = ::GetLastError();
    QSKIP(qPrintable(
      QStringLiteral("The user-scoped DOS drive alias is not available (Win32 error %1).")
        .arg(attributeError)));
  }

  const dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{
      {dedup::PersistedScopeKind::Included, root.path()},
      {dedup::PersistedScopeKind::Included, aliasRoot},
      {dedup::PersistedScopeKind::Excluded, excluded},
    });
  QVERIFY2(
    authorization.allAuthorized(),
    qPrintable(
      authorization.quarantinedScopes.empty()
        ? QStringLiteral("DOS drive alias authorization failed without quarantine detail.")
        : authorization.quarantinedScopes.constFirst().detail));
  QVERIFY(authorization.snapshot);
  QCOMPARE(authorization.authorizedScopes().size(), std::size_t{3});
  QVERIFY(
    dedup::sameAuthorizedScope(
      authorization.authorizedScopes().at(0), authorization.authorizedScopes().at(1)));

  QVector<dedup::ScanVolumePlan::TopologyAccess> accesses;
  const dedup::ScanVolumePlan plan = dedup::ScanVolumePlan::fromAuthorization(
    *authorization.snapshot, [&accesses](const dedup::ScanVolumePlan::TopologyAccess& access) {
      accesses.push_back(access);
    });

  QCOMPARE(plan.devices().size(), qsizetype{1});
  QCOMPARE(plan.deviceSlotForScope(0), qsizetype{0});
  QCOMPARE(plan.deviceSlotForScope(1), qsizetype{0});
  QCOMPARE(plan.deviceSlotForScope(2), qsizetype{-1});
  QCOMPARE(plan.devices().constFirst().scopeIndexes, QVector<qsizetype>({0, 1}));
  QVERIFY(plan.devices().constFirst().volume.key.startsWith(QStringLiteral("win:active-disks:")));
  QVERIFY(!plan.devices().constFirst().volume.rootPath.isEmpty());

  using Access = dedup::ScanVolumePlan::TopologyAccess;
  using AccessKind = dedup::ScanVolumePlan::TopologyAccessKind;
  QHash<qsizetype, QVector<Access>> accessesByScope;
  for (const dedup::ScanVolumePlan::TopologyAccess& access : std::as_const(accesses))
  {
    QVERIFY(access.scopeIndex == 0 || access.scopeIndex == 1);
    accessesByScope[access.scopeIndex].push_back(access);
  }
  QVERIFY(!accessesByScope.contains(2));

  const std::array expectedKinds{
    AccessKind::AuthorizedScopeHandle,
    AccessKind::HandleFinalDosName,
    AccessKind::HandleFinalNtName,
    AccessKind::HandleRemoteProtocol,
    AccessKind::HandleFinalVolumeGuidName,
    AccessKind::ActiveVolumeDiskExtents,
    AccessKind::ActiveVolumeClassification,
  };
  quint64 sharedActiveVolumeToken = 0;
  for (const qsizetype scopeIndex : {qsizetype{0}, qsizetype{1}})
  {
    const QVector<Access>& scopeAccesses = accessesByScope[scopeIndex];
    QCOMPARE(scopeAccesses.size(), static_cast<qsizetype>(expectedKinds.size()));
    for (qsizetype index = 0; index < scopeAccesses.size(); ++index)
    {
      QCOMPARE(scopeAccesses.at(index).kind, expectedKinds.at(static_cast<std::size_t>(index)));
      if (index < 4)
      {
        QCOMPARE(scopeAccesses.at(index).activeVolumeToken, quint64{0});
      }
    }
    const quint64 token = scopeAccesses.at(4).activeVolumeToken;
    QVERIFY(token != 0);
    QCOMPARE(scopeAccesses.at(5).activeVolumeToken, token);
    QCOMPARE(scopeAccesses.at(6).activeVolumeToken, token);
    if (sharedActiveVolumeToken == 0)
    {
      sharedActiveVolumeToken = token;
    }
    QCOMPARE(token, sharedActiveVolumeToken);
  }

  // The closed trace intentionally exposes no operation that accepts a drive
  // list, an arbitrary device path, or a reparse target. Every recorded access is
  // bound either to one of the two retained Included handles or to the active
  // volume GUID derived from that handle.
  QCOMPARE(accesses.size(), qsizetype{14});
  QVERIFY(alias->remove());
#else
  QSKIP("Handle-derived scheduler topology is Windows-only.");
#endif
}

void ScopeAuthorizationTests::topologyClassificationFallsBackToResolvedPhysicalDrive()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  const dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, root.path()}},
    915);
  QVERIFY2(
    authorization.allAuthorized(),
    qPrintable(
      authorization.quarantinedScopes.empty()
        ? QStringLiteral("Physical-drive fallback fixture was not authorized.")
        : authorization.quarantinedScopes.constFirst().detail));
  QVERIFY(authorization.snapshot);

  std::atomic_int extentCalls = 0;
  std::atomic_int classificationCalls = 0;
  QVector<quint32> observedPhysicalDisks;
  dedup::ScanVolumePlan::TopologyProbeOptions options;
  options.probeOverrideForTesting =
    [&](const dedup::ScanVolumePlan::TopologyProbeRequest& request) {
      if (request.kind == dedup::ScanVolumePlan::TopologyAccessKind::ActiveVolumeDiskExtents)
      {
        extentCalls.fetch_add(1, std::memory_order_acq_rel);
        return dedup::ScanVolumePlan::TopologyProbeResult{
          .physicalDiskNumbers = {7},
          .volumeClass = dedup::ResourceGovernor::VolumeClass::Unknown,
          .completed = true,
        };
      }
      if (request.kind == dedup::ScanVolumePlan::TopologyAccessKind::ActiveVolumeClassification)
      {
        classificationCalls.fetch_add(1, std::memory_order_acq_rel);
        if (!request.physicalDiskNumber.has_value())
        {
          // The active volume itself cannot answer the storage-property query;
          // the extent-derived fallback below is the only trusted answer.
          return dedup::ScanVolumePlan::TopologyProbeResult{
            .volumeClass = dedup::ResourceGovernor::VolumeClass::Unknown,
            .completed = true,
          };
        }
        observedPhysicalDisks.push_back(*request.physicalDiskNumber);
        return dedup::ScanVolumePlan::TopologyProbeResult{
          .volumeClass = dedup::ResourceGovernor::VolumeClass::Nvme,
          .completed = true,
        };
      }
      return dedup::ScanVolumePlan::TopologyProbeResult{};
    };

  const dedup::ScanVolumePlan plan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, options);
  QCOMPARE(extentCalls.load(std::memory_order_acquire), 1);
  QCOMPARE(classificationCalls.load(std::memory_order_acquire), 2);
  QCOMPARE(observedPhysicalDisks, QVector<quint32>{7});
  QCOMPARE(plan.devices().size(), qsizetype{1});
  QCOMPARE(
    plan.devices().constFirst().volume.volumeClass,
    dedup::ResourceGovernor::VolumeClass::Nvme);
  QVERIFY(plan.devices().constFirst().volume.key.startsWith(QStringLiteral("win:active-disks:")));

  extentCalls.store(0, std::memory_order_release);
  classificationCalls.store(0, std::memory_order_release);
  observedPhysicalDisks.clear();
  options.probeOverrideForTesting =
    [&](const dedup::ScanVolumePlan::TopologyProbeRequest& request) {
      if (request.kind == dedup::ScanVolumePlan::TopologyAccessKind::ActiveVolumeDiskExtents)
      {
        extentCalls.fetch_add(1, std::memory_order_acq_rel);
        return dedup::ScanVolumePlan::TopologyProbeResult{
          .physicalDiskNumbers = {8},
          .volumeClass = dedup::ResourceGovernor::VolumeClass::Unknown,
          .completed = true,
        };
      }
      if (request.kind == dedup::ScanVolumePlan::TopologyAccessKind::ActiveVolumeClassification)
      {
        classificationCalls.fetch_add(1, std::memory_order_acq_rel);
        if (!request.physicalDiskNumber.has_value())
        {
          return dedup::ScanVolumePlan::TopologyProbeResult{
            .volumeClass = dedup::ResourceGovernor::VolumeClass::Unknown,
            .completed = true,
          };
        }
        observedPhysicalDisks.push_back(*request.physicalDiskNumber);
        return dedup::ScanVolumePlan::TopologyProbeResult{
          .volumeClass = dedup::ResourceGovernor::VolumeClass::FixedSsd,
          .completed = true,
        };
      }
      return dedup::ScanVolumePlan::TopologyProbeResult{};
    };

  const dedup::ScanVolumePlan ssdPlan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, options);
  QCOMPARE(extentCalls.load(std::memory_order_acquire), 1);
  QCOMPARE(classificationCalls.load(std::memory_order_acquire), 2);
  QCOMPARE(observedPhysicalDisks, QVector<quint32>{8});
  QCOMPARE(
    ssdPlan.devices().constFirst().volume.volumeClass,
    dedup::ResourceGovernor::VolumeClass::FixedSsd);

  extentCalls.store(0, std::memory_order_release);
  classificationCalls.store(0, std::memory_order_release);
  observedPhysicalDisks.clear();
  options.probeOverrideForTesting =
    [&](const dedup::ScanVolumePlan::TopologyProbeRequest& request) {
      if (request.kind == dedup::ScanVolumePlan::TopologyAccessKind::ActiveVolumeDiskExtents)
      {
        extentCalls.fetch_add(1, std::memory_order_acq_rel);
        return dedup::ScanVolumePlan::TopologyProbeResult{
          .physicalDiskNumbers = {7, 8},
          .volumeClass = dedup::ResourceGovernor::VolumeClass::Unknown,
          .completed = true,
        };
      }
      if (request.kind == dedup::ScanVolumePlan::TopologyAccessKind::ActiveVolumeClassification)
      {
        classificationCalls.fetch_add(1, std::memory_order_acq_rel);
        if (!request.physicalDiskNumber.has_value())
        {
          return dedup::ScanVolumePlan::TopologyProbeResult{
            .volumeClass = dedup::ResourceGovernor::VolumeClass::Unknown,
            .completed = true,
          };
        }
        observedPhysicalDisks.push_back(*request.physicalDiskNumber);
        return dedup::ScanVolumePlan::TopologyProbeResult{
          .volumeClass = *request.physicalDiskNumber == 7
                            ? dedup::ResourceGovernor::VolumeClass::Nvme
                            : dedup::ResourceGovernor::VolumeClass::FixedSsd,
          .completed = true,
        };
      }
      return dedup::ScanVolumePlan::TopologyProbeResult{};
    };

  const dedup::ScanVolumePlan mixedExtentPlan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, options);
  QCOMPARE(extentCalls.load(std::memory_order_acquire), 1);
  QCOMPARE(classificationCalls.load(std::memory_order_acquire), 3);
  QCOMPARE(observedPhysicalDisks, QVector<quint32>({7, 8}));
  QCOMPARE(
    mixedExtentPlan.devices().constFirst().volume.volumeClass,
    dedup::ResourceGovernor::VolumeClass::Unknown);

  // No extent proof means no storage-property probe, even if such a probe
  // could provide a faster classification. Never guess a physical disk.
  classificationCalls.store(0, std::memory_order_release);
  observedPhysicalDisks.clear();
  options.probeOverrideForTesting =
    [&](const dedup::ScanVolumePlan::TopologyProbeRequest& request) {
      if (request.kind == dedup::ScanVolumePlan::TopologyAccessKind::ActiveVolumeDiskExtents)
      {
        return dedup::ScanVolumePlan::TopologyProbeResult{
          .physicalDiskNumbers = {},
          .volumeClass = dedup::ResourceGovernor::VolumeClass::Unknown,
          .completed = true,
        };
      }
      classificationCalls.fetch_add(1, std::memory_order_acq_rel);
      return dedup::ScanVolumePlan::TopologyProbeResult{
        .volumeClass = dedup::ResourceGovernor::VolumeClass::Nvme,
        .completed = true,
      };
    };
  const dedup::ScanVolumePlan unresolvedExtentPlan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, options);
  QCOMPARE(classificationCalls.load(std::memory_order_acquire), 0);
  QVERIFY(observedPhysicalDisks.isEmpty());
  QCOMPARE(
    unresolvedExtentPlan.devices().constFirst().volume.volumeClass,
    dedup::ResourceGovernor::VolumeClass::Unknown);
#else
  QSKIP("Physical-drive storage classification is Windows-only.");
#endif
}

void ScopeAuthorizationTests::topologyProbeCancellationOwnsExactHandleLeaseAndFallsBack()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString temporaryRoot = QDir::fromNativeSeparators(QDir(root.path()).absolutePath());
  QVERIFY(temporaryRoot.size() >= 3);
  QCOMPARE(temporaryRoot.at(1), QLatin1Char(':'));
  const QString driveRoot = temporaryRoot.left(3);

  const auto handleBudget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, driveRoot}},
    91,
    handleBudget);
  QVERIFY2(
    authorization.allAuthorized(),
    qPrintable(
      authorization.quarantinedScopes.empty()
        ? QStringLiteral("Drive-root authorization failed without quarantine detail.")
        : authorization.quarantinedScopes.constFirst().detail));
  QVERIFY(authorization.snapshot);

  const dedup::OperationHandleBudget::Telemetry before = handleBudget->telemetry();
  QCOMPARE(before.liveHandles, authorization.snapshot->retainedHandleReservation());
  QCOMPARE(before.peakLiveHandles, before.liveHandles);

  std::stop_source stopSource;
  std::promise<void> probeEntered;
  std::future<void> probeEnteredFuture = probeEntered.get_future();
  std::atomic_int probeCalls = 0;
  std::atomic<qsizetype> liveHandlesDuringProbe = -1;
  std::atomic<qsizetype> peakHandlesDuringProbe = -1;
  std::atomic<quint64> observedVolumeToken = 0;
  QVector<dedup::ScanVolumePlan::TopologyAccess> accesses;

  dedup::ScanVolumePlan::TopologyProbeOptions options;
  options.stopToken = stopSource.get_token();
  options.totalTimeout = 400ms;
  options.probeOverrideForTesting =
    [&](const dedup::ScanVolumePlan::TopologyProbeRequest& request) {
      const int call = probeCalls.fetch_add(1, std::memory_order_acq_rel);
      observedVolumeToken.store(request.activeVolumeToken, std::memory_order_release);
      const dedup::OperationHandleBudget::Telemetry during = handleBudget->telemetry();
      liveHandlesDuringProbe.store(during.liveHandles, std::memory_order_release);
      peakHandlesDuringProbe.store(during.peakLiveHandles, std::memory_order_release);
      if (call == 0)
      {
        probeEntered.set_value();
      }
      while (!request.stopToken.stop_requested()
             && std::chrono::steady_clock::now() < request.deadline)
      {
        std::this_thread::sleep_for(1ms);
      }
      return dedup::ScanVolumePlan::TopologyProbeResult{};
    };

  std::future<dedup::ScanVolumePlan> planFuture = std::async(std::launch::async, [&]() {
    return dedup::ScanVolumePlan::fromAuthorization(
      *authorization.snapshot,
      [&](const dedup::ScanVolumePlan::TopologyAccess& access) { accesses.push_back(access); },
      options);
  });
  const bool entered = probeEnteredFuture.wait_for(2s) == std::future_status::ready;
  const auto cancellationStarted = std::chrono::steady_clock::now();
  stopSource.request_stop();
  const bool cancelledPromptly = planFuture.wait_for(500ms) == std::future_status::ready;
  if (!cancelledPromptly)
  {
    static_cast<void>(planFuture.wait_for(2s));
  }
  const auto cancellationElapsed = std::chrono::steady_clock::now() - cancellationStarted;
  const dedup::ScanVolumePlan plan = planFuture.get();
  const dedup::OperationHandleBudget::Telemetry after = handleBudget->telemetry();

  QVERIFY2(entered, "The injected active-volume topology probe was not reached.");
  QVERIFY2(cancelledPromptly, "Topology cancellation exceeded 500 ms.");
  QVERIFY(cancellationElapsed < 500ms);
  QCOMPARE(probeCalls.load(std::memory_order_acquire), 1);
  QVERIFY(observedVolumeToken.load(std::memory_order_acquire) != 0);
  QCOMPARE(liveHandlesDuringProbe.load(std::memory_order_acquire), before.liveHandles + 3);
  QCOMPARE(
    peakHandlesDuringProbe.load(std::memory_order_acquire),
    std::max(before.peakLiveHandles, before.liveHandles + 3));
  QCOMPARE(after.liveHandles, before.liveHandles);
  QCOMPARE(after.totalAcquisitions, before.totalAcquisitions + 2);
  QCOMPARE(after.totalReleases, before.totalReleases + 2);
  QCOMPARE(after.peakLiveHandles, std::max(before.peakLiveHandles, before.liveHandles + 3));

  QCOMPARE(plan.devices().size(), qsizetype{1});
  QCOMPARE(plan.deviceKeyForScope(0), QStringLiteral("scheduler:unknown-local"));
  QCOMPARE(
    plan.devices().constFirst().volume.volumeClass, dedup::ResourceGovernor::VolumeClass::Unknown);
  QVERIFY(!accesses.isEmpty());
  for (const dedup::ScanVolumePlan::TopologyAccess& access : std::as_const(accesses))
  {
    QVERIFY(access.scopeIndex == 0);
    QVERIFY(
      access.kind == dedup::ScanVolumePlan::TopologyAccessKind::AuthorizedScopeHandle
      || access.kind == dedup::ScanVolumePlan::TopologyAccessKind::HandleFinalDosName
      || access.kind == dedup::ScanVolumePlan::TopologyAccessKind::HandleFinalNtName
      || access.kind == dedup::ScanVolumePlan::TopologyAccessKind::HandleRemoteProtocol
      || access.kind == dedup::ScanVolumePlan::TopologyAccessKind::HandleFinalVolumeGuidName
      || access.kind == dedup::ScanVolumePlan::TopologyAccessKind::ActiveVolumeDiskExtents);
    QVERIFY(access.kind != dedup::ScanVolumePlan::TopologyAccessKind::ActiveVolumeClassification);
  }
#else
  QSKIP("Bounded active-volume topology probes are Windows-only.");
#endif
}

void ScopeAuthorizationTests::topologySynchronousMetadataCancellationOwnsDuplicateHandleLease()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString temporaryRoot = QDir::fromNativeSeparators(QDir(root.path()).absolutePath());
  QVERIFY(temporaryRoot.size() >= 3);
  const QString driveRoot = temporaryRoot.left(3);

  const auto handleBudget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, driveRoot}},
    911,
    handleBudget);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot);
  const dedup::OperationHandleBudget::Telemetry before = handleBudget->telemetry();

  std::stop_source stopSource;
  std::promise<void> metadataEntered;
  std::future<void> metadataEnteredFuture = metadataEntered.get_future();
  std::atomic_bool signalled = false;
  std::atomic<qsizetype> liveHandlesDuringMetadata = -1;
  dedup::ScanVolumePlan::TopologyProbeOptions options;
  options.stopToken = stopSource.get_token();
  options.totalTimeout = 400ms;
  options.beforeSynchronousTopologyForTesting =
    [&](const dedup::ScanVolumePlan::TopologyProbeRequest& request) {
      liveHandlesDuringMetadata.store(
        handleBudget->telemetry().liveHandles, std::memory_order_release);
      if (!signalled.exchange(true, std::memory_order_acq_rel))
      {
        metadataEntered.set_value();
      }
      while (!request.stopToken.stop_requested()
             && std::chrono::steady_clock::now() < request.deadline)
      {
        std::this_thread::sleep_for(1ms);
      }
    };

  std::future<dedup::ScanVolumePlan> planFuture = std::async(std::launch::async, [&]() {
    return dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, options);
  });
  QVERIFY(metadataEnteredFuture.wait_for(2s) == std::future_status::ready);
  const auto cancellationStarted = std::chrono::steady_clock::now();
  stopSource.request_stop();
  const bool cancelledPromptly = planFuture.wait_for(500ms) == std::future_status::ready;
  if (!cancelledPromptly)
  {
    static_cast<void>(planFuture.wait_for(2s));
  }
  const auto elapsed = std::chrono::steady_clock::now() - cancellationStarted;
  const dedup::ScanVolumePlan plan = planFuture.get();
  const dedup::OperationHandleBudget::Telemetry after = handleBudget->telemetry();

  QVERIFY2(cancelledPromptly, "Synchronous topology metadata cancellation exceeded 500 ms.");
  QVERIFY(elapsed < 500ms);
  QCOMPARE(liveHandlesDuringMetadata.load(std::memory_order_acquire), before.liveHandles + 1);
  QCOMPARE(after.liveHandles, before.liveHandles);
  QCOMPARE(after.totalAcquisitions, before.totalAcquisitions + 1);
  QCOMPARE(after.totalReleases, before.totalReleases + 1);
  QCOMPARE(after.peakLiveHandles, std::max(before.peakLiveHandles, before.liveHandles + 1));
  QCOMPARE(plan.devices().size(), qsizetype{1});
  QCOMPARE(plan.deviceKeyForScope(0), QStringLiteral("scheduler:unknown-local"));
#else
  QSKIP("Cancellable handle-bound topology metadata is Windows-only.");
#endif
}

void ScopeAuthorizationTests::topologyNonCooperativeMetadataQuarantineIsBoundedAndRetainsLease()
{
#ifdef Q_OS_WIN
  std::atomic_bool releaseWorker = false;
  struct ReleaseWorker final
  {
    std::atomic_bool& release;
    ~ReleaseWorker()
    {
      release.store(true, std::memory_order_release);
      QElapsedTimer wait;
      wait.start();
      while (dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting()
                 .quarantinedSynchronousWorkers
               != 0
             && wait.elapsed() < 2000)
      {
        QThread::msleep(1);
      }
    }
  } releaseGuard{releaseWorker};

  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString temporaryRoot = QDir::fromNativeSeparators(QDir(root.path()).absolutePath());
  const QString driveRoot = temporaryRoot.left(3);
  const auto handleBudget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, driveRoot}},
    912,
    handleBudget);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot);
  const dedup::OperationHandleBudget::Telemetry before = handleBudget->telemetry();

  std::promise<void> metadataEntered;
  std::future<void> metadataEnteredFuture = metadataEntered.get_future();
  std::atomic_bool signalled = false;
  std::atomic_int hookCalls = 0;
  dedup::ScanVolumePlan::TopologyProbeOptions options;
  options.totalTimeout = 50ms;
  options.beforeSynchronousTopologyForTesting =
    [&](const dedup::ScanVolumePlan::TopologyProbeRequest&) {
      hookCalls.fetch_add(1, std::memory_order_acq_rel);
      if (!signalled.exchange(true, std::memory_order_acq_rel))
      {
        metadataEntered.set_value();
      }
      while (!releaseWorker.load(std::memory_order_acquire))
      {
        QThread::msleep(1);
      }
    };

  const auto started = std::chrono::steady_clock::now();
  const dedup::ScanVolumePlan plan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, options);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  QVERIFY(metadataEnteredFuture.wait_for(0ms) == std::future_status::ready);
  QVERIFY2(elapsed < 500ms, "Non-cooperative topology metadata exceeded the cancellation bound.");
  QCOMPARE(plan.devices().size(), qsizetype{1});
  QCOMPARE(plan.deviceKeyForScope(0), QStringLiteral("scheduler:unknown-local"));

  const auto quarantined = dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting();
  QCOMPARE(quarantined.quarantinedSynchronousWorkers, std::uint32_t{1});
  QCOMPARE(quarantined.retainedScopeHandles, qsizetype{1});
  const dedup::OperationHandleBudget::Telemetry during = handleBudget->telemetry();
  QCOMPARE(during.liveHandles, before.liveHandles + 1);
  QCOMPARE(during.totalAcquisitions, before.totalAcquisitions + 1);

  dedup::ScanVolumePlan::TopologyProbeOptions blockedOptions;
  blockedOptions.beforeSynchronousTopologyForTesting =
    [&](const dedup::ScanVolumePlan::TopologyProbeRequest&) {
      hookCalls.fetch_add(1, std::memory_order_acq_rel);
    };
  const dedup::ScanVolumePlan blockedPlan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, blockedOptions);
  QCOMPARE(blockedPlan.devices().size(), qsizetype{1});
  QCOMPARE(blockedPlan.deviceKeyForScope(0), QStringLiteral("scheduler:unknown-local"));
  QCOMPARE(hookCalls.load(std::memory_order_acquire), 1);
  QCOMPARE(handleBudget->telemetry().totalAcquisitions, before.totalAcquisitions + 1);

  releaseWorker.store(true, std::memory_order_release);
  QElapsedTimer reaped;
  reaped.start();
  while (dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting()
             .quarantinedSynchronousWorkers
           != 0
         && reaped.elapsed() < 2000)
  {
    QThread::msleep(1);
  }
  const auto released = dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting();
  QCOMPARE(released.quarantinedSynchronousWorkers, std::uint32_t{0});
  QCOMPARE(released.retainedScopeHandles, qsizetype{0});
  const dedup::OperationHandleBudget::Telemetry after = handleBudget->telemetry();
  QCOMPARE(after.liveHandles, before.liveHandles);
  QCOMPARE(after.totalReleases, before.totalReleases + 1);
#else
  QSKIP("Bounded synchronous topology quarantine is Windows-only.");
#endif
}

void ScopeAuthorizationTests::topologyWorkerStartFailureQuarantinesOwnedHandleWithoutCallerCleanup()
{
#ifdef Q_OS_WIN
  struct FailedWorkerCleanup final
  {
    ~FailedWorkerCleanup()
    {
      static_cast<void>(dedup::ScanVolumePlan::releaseFailedTopologyWorkerQuarantineForTesting());
      QElapsedTimer wait;
      wait.start();
      while (dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting()
                 .quarantinedSynchronousWorkers
               != 0
             && wait.elapsed() < 2'000)
      {
        QThread::msleep(1);
      }
    }
  } cleanup;

  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString temporaryRoot = QDir::fromNativeSeparators(QDir(root.path()).absolutePath());
  const QString driveRoot = temporaryRoot.left(3);
  const auto handleBudget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, driveRoot}},
    913,
    handleBudget);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot);
  const dedup::OperationHandleBudget::Telemetry before = handleBudget->telemetry();

  dedup::ScanVolumePlan::TopologyProbeOptions options;
  options.totalTimeout = 400ms;
  options.simulateWorkerStartFailureForTesting = true;
  const auto started = std::chrono::steady_clock::now();
  const dedup::ScanVolumePlan plan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, options);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  QVERIFY2(elapsed < 500ms, "Topology worker-start failure ran caller-side cleanup.");
  QCOMPARE(plan.devices().size(), qsizetype{1});
  QCOMPARE(plan.deviceKeyForScope(0), QStringLiteral("scheduler:unknown-local"));

  const auto quarantined = dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting();
  QCOMPARE(quarantined.quarantinedSynchronousWorkers, std::uint32_t{1});
  QCOMPARE(quarantined.retainedScopeHandles, qsizetype{1});
  const dedup::OperationHandleBudget::Telemetry during = handleBudget->telemetry();
  QCOMPARE(during.liveHandles, before.liveHandles + 1);
  QCOMPARE(during.totalAcquisitions, before.totalAcquisitions + 1);

  dedup::ScanVolumePlan::TopologyProbeOptions blockedOptions;
  const dedup::ScanVolumePlan blocked =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, blockedOptions);
  QCOMPARE(blocked.devices().size(), qsizetype{1});
  QCOMPARE(blocked.deviceKeyForScope(0), QStringLiteral("scheduler:unknown-local"));

  // Merely requesting the next production plan must start cleanup on the
  // already-owned failed task. No caller-side test release, CloseHandle, or
  // join is allowed.
  QElapsedTimer reaped;
  reaped.start();
  while (dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting()
             .quarantinedSynchronousWorkers
           != 0
         && reaped.elapsed() < 2'000)
  {
    QThread::msleep(1);
  }
  const auto released = dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting();
  QCOMPARE(released.quarantinedSynchronousWorkers, std::uint32_t{0});
  QCOMPARE(released.retainedScopeHandles, qsizetype{0});
  const dedup::OperationHandleBudget::Telemetry after = handleBudget->telemetry();
  QCOMPARE(after.liveHandles, before.liveHandles);
  QVERIFY(after.totalReleases >= before.totalReleases + 1);

  const dedup::ScanVolumePlan reusable =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, blockedOptions);
  QCOMPARE(reusable.devices().size(), qsizetype{1});
  QVERIFY(handleBudget->telemetry().totalAcquisitions >= before.totalAcquisitions + 2);
#else
  QSKIP("Topology worker launch quarantine is Windows-only.");
#endif
}

void ScopeAuthorizationTests::topologyProbeQuarantineIsBoundedAndRetainsEventLease()
{
#ifdef Q_OS_WIN
  struct SyntheticQuarantineCleanup final
  {
    ~SyntheticQuarantineCleanup()
    {
      static_cast<void>(dedup::ScanVolumePlan::releaseSyntheticTopologyProbeQuarantineForTesting());
    }
  } cleanup;
  static_cast<void>(dedup::ScanVolumePlan::releaseSyntheticTopologyProbeQuarantineForTesting());
  const auto initialQuarantine =
    dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting();
  QCOMPARE(initialQuarantine.inFlightOperations, std::uint32_t{0});
  QCOMPARE(initialQuarantine.quarantinedOperations, std::uint32_t{0});
  QCOMPARE(initialQuarantine.retainedEventHandles, qsizetype{0});

  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString temporaryRoot = QDir::fromNativeSeparators(QDir(root.path()).absolutePath());
  QVERIFY(temporaryRoot.size() >= 3);
  QCOMPARE(temporaryRoot.at(1), QLatin1Char(':'));
  const QString driveRoot = temporaryRoot.left(3);

  const auto handleBudget = std::make_shared<dedup::OperationHandleBudget>();
  const dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{{dedup::PersistedScopeKind::Included, driveRoot}},
    92,
    handleBudget);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot);
  const dedup::OperationHandleBudget::Telemetry before = handleBudget->telemetry();

  dedup::ScanVolumePlan::TopologyProbeOptions options;
  options.totalTimeout = 400ms;
  options.simulatePendingIoTimeoutForTesting = true;
  const dedup::ScanVolumePlan plan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, options);
  QCOMPARE(plan.devices().size(), qsizetype{1});
  QCOMPARE(plan.deviceKeyForScope(0), QStringLiteral("scheduler:unknown-local"));

  const auto quarantined = dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting();
  QCOMPARE(quarantined.inFlightOperations, std::uint32_t{0});
  QCOMPARE(quarantined.quarantinedOperations, std::uint32_t{1});
  QCOMPARE(quarantined.retainedEventHandles, qsizetype{1});
  const dedup::OperationHandleBudget::Telemetry during = handleBudget->telemetry();
  QCOMPARE(during.liveHandles, before.liveHandles + 1);
  QCOMPARE(during.peakLiveHandles, std::max(before.peakLiveHandles, before.liveHandles + 3));
  QCOMPARE(during.totalAcquisitions, before.totalAcquisitions + 2);
  QCOMPARE(during.totalReleases, before.totalReleases + 2);

  std::atomic_int overrideCalls = 0;
  dedup::ScanVolumePlan::TopologyProbeOptions blockedOptions;
  blockedOptions.probeOverrideForTesting = [&](const dedup::ScanVolumePlan::TopologyProbeRequest&) {
    overrideCalls.fetch_add(1, std::memory_order_acq_rel);
    return dedup::ScanVolumePlan::TopologyProbeResult{
      .physicalDiskNumbers = {77},
      .volumeClass = dedup::ResourceGovernor::VolumeClass::Nvme,
      .completed = true,
    };
  };
  const dedup::ScanVolumePlan blockedPlan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, blockedOptions);
  QCOMPARE(overrideCalls.load(std::memory_order_acquire), 0);
  QCOMPARE(blockedPlan.devices().size(), qsizetype{1});
  QCOMPARE(blockedPlan.deviceKeyForScope(0), QStringLiteral("scheduler:unknown-local"));
  const auto stillQuarantined = dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting();
  QCOMPARE(stillQuarantined.quarantinedOperations, std::uint32_t{1});
  QCOMPARE(stillQuarantined.retainedEventHandles, qsizetype{1});
  QCOMPARE(handleBudget->telemetry().totalAcquisitions, before.totalAcquisitions + 2);

  QVERIFY(dedup::ScanVolumePlan::releaseSyntheticTopologyProbeQuarantineForTesting());
  const auto released = dedup::ScanVolumePlan::topologyProbeQuarantineTelemetryForTesting();
  QCOMPARE(released.inFlightOperations, std::uint32_t{0});
  QCOMPARE(released.quarantinedOperations, std::uint32_t{0});
  QCOMPARE(released.retainedEventHandles, qsizetype{0});
  const dedup::OperationHandleBudget::Telemetry after = handleBudget->telemetry();
  QCOMPARE(after.liveHandles, before.liveHandles);
  QCOMPARE(after.totalAcquisitions, before.totalAcquisitions + 2);
  QCOMPARE(after.totalReleases, before.totalReleases + 3);
#else
  QSKIP("Native topology quarantine is Windows-only.");
#endif
}

void ScopeAuthorizationTests::topologyProbeDefaultDeadlineIsPlanWideAndConservative()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString first = QDir(root.path()).filePath(QStringLiteral("first"));
  const QString second = QDir(root.path()).filePath(QStringLiteral("second"));
  QVERIFY(QDir().mkpath(first));
  QVERIFY(QDir().mkpath(second));

  const dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    QVector<dedup::PersistedScope>{
      {dedup::PersistedScopeKind::Included, first},
      {dedup::PersistedScopeKind::Included, second},
    });
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot);

  std::atomic_int probeCalls = 0;
  dedup::ScanVolumePlan::TopologyProbeOptions options;
  options.probeOverrideForTesting =
    [&](const dedup::ScanVolumePlan::TopologyProbeRequest& request) {
      probeCalls.fetch_add(1, std::memory_order_acq_rel);
      while (std::chrono::steady_clock::now() < request.deadline)
      {
        std::this_thread::sleep_for(1ms);
      }
      return dedup::ScanVolumePlan::TopologyProbeResult{};
    };

  const auto started = std::chrono::steady_clock::now();
  const dedup::ScanVolumePlan plan =
    dedup::ScanVolumePlan::fromAuthorization(*authorization.snapshot, {}, options);
  const auto elapsed = std::chrono::steady_clock::now() - started;

  QVERIFY2(elapsed < 500ms, "The production-default topology plan deadline exceeded 500 ms.");
  QCOMPARE(probeCalls.load(std::memory_order_acquire), 1);
  QCOMPARE(plan.devices().size(), qsizetype{1});
  QCOMPARE(plan.deviceKeyForScope(0), QStringLiteral("scheduler:unknown-local"));
  QCOMPARE(plan.deviceKeyForScope(1), QStringLiteral("scheduler:unknown-local"));
#else
  QSKIP("Bounded active-volume topology probes are Windows-only.");
#endif
}

void ScopeAuthorizationTests::quarantinesInvalidAndMissingLocators()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString missing = QDir(root.path()).filePath(QStringLiteral("missing"));

  const QVector<dedup::PersistedScope> persisted{
    {dedup::PersistedScopeKind::Included, QString()},
    {dedup::PersistedScopeKind::Excluded, missing},
  };
  const dedup::ScopeAuthorizationResult result = dedup::authorizePersistedScopes(persisted);

  QVERIFY(!result.allAuthorized());
  QVERIFY(result.authorizedScopes().empty());
  QCOMPARE(result.quarantinedScopes.size(), 2);
  QCOMPARE(result.quarantinedScopes.at(0).reason, dedup::ScopeQuarantineReason::InvalidLocator);
  QVERIFY(!result.quarantinedScopes.at(0).identityError.has_value());
  QCOMPARE(result.quarantinedScopes.at(0).locator, QString());
  QCOMPARE(result.quarantinedScopes.at(1).reason, dedup::ScopeQuarantineReason::MissingPath);
  QCOMPARE(result.quarantinedScopes.at(1).locator, missing);
  QVERIFY(result.quarantinedScopes.at(1).identityError.has_value());
  QCOMPARE(
    result.quarantinedScopes.at(1).identityError->code, dedup::FileIdentityErrorCode::PathNotFound);
  QVERIFY(!result.quarantinedScopes.at(1).detail.isEmpty());
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::quarantinesRegularFiles()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString filePath = QDir(root.path()).filePath(QStringLiteral("not-a-directory.bin"));
  QVERIFY(writeFile(filePath));

  const dedup::ScopeAuthorizationResult result = dedup::authorizePersistedScopes({filePath}, {});

  QVERIFY(result.authorizedScopes().empty());
  QCOMPARE(result.quarantinedScopes.size(), 1);
  QCOMPARE(result.quarantinedScopes.constFirst().locator, filePath);
  QCOMPARE(
    result.quarantinedScopes.constFirst().reason, dedup::ScopeQuarantineReason::NotDirectory);
  QVERIFY(!result.quarantinedScopes.constFirst().identityError.has_value());
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::quarantinesDirectoryReparsePoints()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  QVERIFY(QDir(root.path()).mkpath(QStringLiteral("target")));
  const QString target = QDir(root.path()).filePath(QStringLiteral("target"));
  const QString link = QDir(root.path()).filePath(QStringLiteral("scope-link"));
  const QString nativeTarget = QDir::toNativeSeparators(target);
  const QString nativeLink = QDir::toNativeSeparators(link);
  constexpr DWORD kAllowUnprivilegedCreate = 0x2U;
  if (!CreateSymbolicLinkW(
        reinterpret_cast<LPCWSTR>(nativeLink.utf16()),
        reinterpret_cast<LPCWSTR>(nativeTarget.utf16()),
        SYMBOLIC_LINK_FLAG_DIRECTORY | kAllowUnprivilegedCreate))
  {
    QSKIP(qPrintable(QStringLiteral("Directory symlink creation unavailable (Win32 error %1).")
                       .arg(GetLastError())));
  }

  const dedup::ScopeAuthorizationResult result = dedup::authorizePersistedScopes({link}, {});

  QVERIFY(result.authorizedScopes().empty());
  QCOMPARE(result.quarantinedScopes.size(), 1);
  QCOMPARE(
    result.quarantinedScopes.constFirst().reason, dedup::ScopeQuarantineReason::ReparsePoint);
  QVERIFY(result.quarantinedScopes.constFirst().identityError.has_value());
  QCOMPARE(
    result.quarantinedScopes.constFirst().identityError->code,
    dedup::FileIdentityErrorCode::UnauthorizedReparsePoint);
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::quarantinesJunctionScopeToApplicationDirectory()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());
  const QString applicationDirectory = QCoreApplication::applicationDirPath();
  QVERIFY(!applicationDirectory.isEmpty());
  const QString junction = QDir(root.path()).filePath(QStringLiteral("application-directory-junction"));
  DWORD junctionError = ERROR_SUCCESS;
  const JunctionCreationStatus junctionStatus = createDirectoryJunction(
    applicationDirectory, junction, &junctionError);
  if (junctionStatus == JunctionCreationStatus::UnsupportedFilesystem)
  {
    QSKIP(qPrintable(QStringLiteral("Directory junction creation unavailable (Win32 error %1).")
                      .arg(junctionError)));
  }
  QCOMPARE(junctionStatus, JunctionCreationStatus::Created);
  // QTemporaryDir cleanup must never encounter a live junction to the build
  // directory: recursive cleanup can otherwise traverse the mount point and
  // remove unrelated build artifacts. This guard is destroyed before root.
  const ScopedDirectoryJunction junctionCleanup(junction, &root);
  QVERIFY(dedup::isIntrinsicProtectedRootFilesystemPath(dedup::nativePath(junction)));

  const dedup::ScopeAuthorizationResult result =
    dedup::authorizePersistedScopes({junction}, {});
  QVERIFY(result.authorizedScopes().empty());
  QCOMPARE(result.quarantinedScopes.size(), qsizetype{1});
  QCOMPARE(
    result.quarantinedScopes.constFirst().reason,
    dedup::ScopeQuarantineReason::IntrinsicProtectedPath);
  QVERIFY(!result.quarantinedScopes.constFirst().identityError.has_value());
#else
  QSKIP("Junction scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::physicalIdentityIsAuthoritative()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString firstPath = QDir(temporary.path()).filePath(QStringLiteral("IdentityScope"));
  const QString differentPath = QDir(temporary.path()).filePath(QStringLiteral("DifferentScope"));
  QVERIFY(QDir().mkpath(firstPath));
  QVERIFY(QDir().mkpath(differentPath));
  QString aliasPath = firstPath;
  aliasPath.replace(QStringLiteral("IdentityScope"), QStringLiteral("identityscope"));

  const dedup::ScopeAuthorizationResult first = dedup::authorizePersistedScopes({firstPath}, {});
  const dedup::ScopeAuthorizationResult alias = dedup::authorizePersistedScopes({aliasPath}, {});
  const dedup::ScopeAuthorizationResult different =
    dedup::authorizePersistedScopes({differentPath}, {});
  QVERIFY(first.allAuthorized());
  QVERIFY(alias.allAuthorized());
  QVERIFY(different.allAuthorized());
  QVERIFY(first.authorizedScopes().front().locator() != alias.authorizedScopes().front().locator());
  QVERIFY(
    dedup::sameAuthorizedScope(first.authorizedScopes().front(), alias.authorizedScopes().front()));
  QVERIFY(!dedup::sameAuthorizedScope(
    first.authorizedScopes().front(), different.authorizedScopes().front()));
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::snapshotRetainsAuthorizedRootHandleAcrossReplacement()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString movedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized-moved"));
  QVERIFY(QDir().mkpath(authorizedRoot));
  QVERIFY(writeFile(QDir(authorizedRoot).filePath(QStringLiteral("original.bin"))));

  const dedup::ScopeAuthorizationResult result =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 41U);
  QVERIFY(result.allAuthorized());
  QVERIFY(result.snapshot != nullptr);
  QCOMPARE(result.snapshot->authorizationEpoch(), quint64{41});
  QCOMPARE(result.snapshot->authorizedScopes().size(), 1U);

  const dedup::AuthorizedScope& scope = result.snapshot->authorizedScopes().front();
  const dedup::PhysicalFileIdentity originalIdentity = scope.identity();

  const bool rootMoveSucceeded =
    MoveFileExW(
      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(authorizedRoot).utf16()),
      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(movedRoot).utf16()),
      MOVEFILE_WRITE_THROUGH)
    != FALSE;
  const DWORD rootMoveError = rootMoveSucceeded ? ERROR_SUCCESS : GetLastError();
  QVERIFY2(rootMoveSucceeded, qPrintable(QString::number(rootMoveError)));
  QVERIFY(QDir(movedRoot).exists());
  QVERIFY(QDir().mkpath(authorizedRoot));
  QVERIFY(writeFile(QDir(authorizedRoot).filePath(QStringLiteral("replacement.bin"))));

  const auto retainedIdentity = dedup::queryPhysicalFileHandle(scope.openedScope());
  QVERIFY(retainedIdentity.has_value());
  QVERIFY(dedup::samePhysicalFile(originalIdentity, *retainedIdentity));
  const auto replacement = dedup::inspectPhysicalFile(dedup::nativePath(authorizedRoot));
  QVERIFY(replacement.has_value());
  QVERIFY(!dedup::samePhysicalFile(originalIdentity, replacement->identity));
  const auto rebound = revalidateAuthorizedScopeForTesting(*result.snapshot, 0);
  QVERIFY(!rebound.has_value());
  QCOMPARE(rebound.error().code, dedup::FileIdentityErrorCode::PathChangedDuringInspection);
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::authorizedPathRetainsSnapshotLeaseUntilPathCloses()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString child = QDir(authorizedRoot).filePath(QStringLiteral("child.bin"));
  QVERIFY(QDir().mkpath(authorizedRoot));
  QVERIFY(writeFile(child));

  qsizetype retainedHandles = 0;
  {
    const dedup::ScopeAuthorizationResult probe =
      dedup::authorizePersistedScopes({authorizedRoot}, {});
    QVERIFY(probe.allAuthorized());
    QVERIFY(probe.snapshot != nullptr);
    retainedHandles = probe.snapshot->retainedHandleReservation();
  }
  QVERIFY(retainedHandles > 0);
  QVERIFY(retainedHandles < dedup::OperationHandleBudget::MaximumHandles);
  const std::filesystem::path childRelative = dedup::nativePath(QStringLiteral("child.bin"));
  const qsizetype pathHandles = dedup::authorizedPathHandleReservation(childRelative);
  QVERIFY(pathHandles > 0);

  const qsizetype baselineHandles = currentProcessHandleCount();
  QVERIFY(baselineHandles >= 0);
  auto budget =
    std::make_shared<dedup::OperationHandleBudget>(0, retainedHandles + pathHandles + 1);
  std::optional<dedup::AuthorizedPath> survivingPath;
  {
    dedup::ScopeAuthorizationResult authorization =
      dedup::authorizePersistedScopes({authorizedRoot}, {}, 211U, budget);
    QVERIFY(authorization.allAuthorized());
    QVERIFY(authorization.snapshot != nullptr);
    QCOMPARE(authorization.snapshot->retainedHandleReservation(), retainedHandles);

    auto opened = openAuthorizedPathForTesting(*authorization.snapshot, 0, childRelative);
    QVERIFY(opened.has_value());
    QCOMPARE(opened->retainedHandleReservation(), pathHandles);
    QCOMPARE(dedup::nativeHandleCount(opened->openedFile()), pathHandles);
    survivingPath.emplace(std::move(*opened));
    authorization.snapshot.reset();

    QCOMPARE(budget->telemetry().liveHandles, retainedHandles + pathHandles);
    const auto heldIdentity = survivingPath->queryOpenedFileIdentity();
    QVERIFY(heldIdentity.has_value());
    auto finalSlot = budget->tryAcquire(1);
    QVERIFY(finalSlot.acquired());
    const auto overflow = budget->tryAcquire(1);
    QCOMPARE(overflow.outcome, dedup::OperationHandleBudget::AcquireOutcome::WouldBlock);
    finalSlot.lease.release();
  }

  QCOMPARE(budget->telemetry().liveHandles, retainedHandles + pathHandles);
  survivingPath.reset();
  QCOMPARE(budget->telemetry().liveHandles, qsizetype{0});
  QCOMPARE(currentProcessHandleCount(), baselineHandles);
#else
  QSKIP("Native-handle scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::directoryProofReusesParentWithoutAuthorizingAReplacementNamespace()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString albumPath = QDir(authorizedRoot).filePath(QStringLiteral("album"));
  const QString movedAlbumPath =
    QDir(authorizedRoot).filePath(QStringLiteral("album-original"));
  QVERIFY(QDir().mkpath(albumPath));
  QVERIFY(writeFile(QDir(albumPath).filePath(QStringLiteral("a.bin"))));
  QVERIFY(writeFile(QDir(albumPath).filePath(QStringLiteral("b.bin"))));

  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 313U);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot != nullptr);
  const std::filesystem::path albumRelative = dedup::nativePath(QStringLiteral("album"));
  auto proof =
    openAuthorizedDirectoryProofForTesting(*authorization.snapshot, 0, albumRelative);
  QVERIFY(proof.has_value());
  QCOMPARE(proof->authorizationEpoch(), quint64{313});
  QCOMPARE(proof->retainedHandleReservation(),
           dedup::authorizedPathHandleReservation(albumRelative));

  const std::filesystem::path firstRelative =
    dedup::nativePath(QStringLiteral("album/a.bin"));
  const std::filesystem::path secondRelative =
    dedup::nativePath(QStringLiteral("album/b.bin"));
  {
    auto first = openAuthorizedPathFromDirectoryProofForTesting(
      *authorization.snapshot, *proof, firstRelative);
    auto second = openAuthorizedPathFromDirectoryProofForTesting(
      *authorization.snapshot, *proof, secondRelative);
    QVERIFY(first.has_value());
    QVERIFY(second.has_value());
    QVERIFY(dedup::authorizedPathMatchesSnapshot(*first, *authorization.snapshot));
    QVERIFY(dedup::authorizedPathMatchesSnapshot(*second, *authorization.snapshot));
    QVERIFY(revalidateAuthorizedPathForTesting(*first, *authorization.snapshot).has_value());
    QVERIFY(revalidateAuthorizedPathForTesting(*second, *authorization.snapshot).has_value());
  }

  const bool moved = MoveFileExW(
    reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(albumPath).utf16()),
    reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(movedAlbumPath).utf16()),
    MOVEFILE_WRITE_THROUGH)
                     != FALSE;
  const DWORD moveError = moved ? ERROR_SUCCESS : GetLastError();
  QVERIFY2(moved, qPrintable(QString::number(moveError)));
  QVERIFY(QDir().mkpath(albumPath));
  QVERIFY(writeFile(QDir(albumPath).filePath(QStringLiteral("a.bin"))));

  // The retained proof still opens the original directory object, but the
  // mandatory locator-bound revalidation must reject that detached namespace.
  auto stale = openAuthorizedPathFromDirectoryProofForTesting(
    *authorization.snapshot, *proof, firstRelative);
  QVERIFY(stale.has_value());
  const auto rebound = revalidateAuthorizedPathForTesting(*stale, *authorization.snapshot);
  QVERIFY(!rebound.has_value());
  QCOMPARE(rebound.error().code, dedup::FileIdentityErrorCode::PathChangedDuringInspection);
#else
  QSKIP("Authorized parent-directory proofs are Windows-only.");
#endif
}

void ScopeAuthorizationTests::opensChildrenRelativeToAuthorizedRootAndRejectsReparseAncestors()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString outsideRoot = QDir(temporary.path()).filePath(QStringLiteral("outside"));
  QVERIFY(QDir().mkpath(QDir(authorizedRoot).filePath(QStringLiteral("child"))));
  QVERIFY(QDir().mkpath(outsideRoot));
  const QString inside = QDir(authorizedRoot).filePath(QStringLiteral("child/inside.bin"));
  const QString outside = QDir(outsideRoot).filePath(QStringLiteral("outside.bin"));
  QVERIFY(writeFile(inside));
  QVERIFY(writeFile(outside));

  const dedup::ScopeAuthorizationResult result =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 73U);
  QVERIFY(result.allAuthorized());
  QVERIFY(result.snapshot != nullptr);

  const auto opened = openAuthorizedPathForTesting(
    *result.snapshot, 0, dedup::nativePath(QStringLiteral("child/inside.bin")));
  QVERIFY(opened.has_value());
  QVERIFY(opened->openedFile().handle.valid());
  QVERIFY(opened->owningScope().handle.valid());
  QCOMPARE(opened->authorizationEpoch(), quint64{73});
  QCOMPARE(opened->trashCapability(), dedup::TrashCapability::RecycleBin);
  QVERIFY(dedup::authorizedPathMatchesSnapshot(*opened, *result.snapshot));
  const qsizetype relativeRevalidationHeadroom =
    dedup::authorizedPathRevalidationHeadroomReservation(*opened, *result.snapshot);
  const qsizetype absoluteRevalidationHeadroom =
    dedup::absolutePathHandleReservation(opened->normalizedLocator());
  QCOMPARE(
    dedup::authorizedPathPhysicalRevalidationHeadroomReservation(*opened, *result.snapshot),
    std::max(relativeRevalidationHeadroom, absoluteRevalidationHeadroom));
  auto mutationHeadroom = result.snapshot->handleBudget()->tryAcquire(
    dedup::authorizedPathMutationHeadroomReservation(*opened, *result.snapshot));
  QVERIFY(mutationHeadroom);
  const auto mutationHandle =
    dedup::openAuthorizedPathForMutation(*opened, *result.snapshot, mutationHeadroom.lease);
  QVERIFY(mutationHandle.has_value());

  const QString link = QDir(authorizedRoot).filePath(QStringLiteral("inserted-junction"));
  DWORD junctionError = ERROR_SUCCESS;
  const JunctionCreationStatus junctionStatus =
    createDirectoryJunction(outsideRoot, link, &junctionError);
  QCOMPARE(junctionStatus, JunctionCreationStatus::Created);

  const auto escaped = openAuthorizedPathForTesting(
    *result.snapshot, 0, dedup::nativePath(QStringLiteral("inserted-junction/outside.bin")));
  QVERIFY(!escaped.has_value());
  QCOMPARE(escaped.error().code, dedup::FileIdentityErrorCode::UnauthorizedReparsePoint);
  const dedup::FileInspectionPolicy cloudReadPolicy{
    .reparseAccess = dedup::ReparseAccessPolicy::AllowCloudReadTraversal};
  const auto cloudEscaped = dedup::inspectPhysicalChildForRead(
    result.authorizedScopes().front().openedScope(),
    dedup::nativePath(QStringLiteral("inserted-junction/outside.bin")), cloudReadPolicy);
  QVERIFY(!cloudEscaped);
  QCOMPARE(cloudEscaped.error().code, dedup::FileIdentityErrorCode::UnauthorizedReparsePoint);
  for (quint32 variation = 0; variation < 16; ++variation)
  {
    const quint32 tag = 0x9000001AU | (variation << 12U);
    QVERIFY(dedup::isCloudReparseTag(tag));
    QVERIFY(dedup::rejectedReparsePoint(dedup::kFileAttributeReparsePoint, tag));
    QVERIFY(!dedup::rejectedReparsePoint(dedup::kFileAttributeReparsePoint, tag,
      dedup::ReparseAccessPolicy::AllowCloudReadTraversal));
  }
  for (const quint32 tag : {0xA0000003U, 0xA000000CU, 0x9001001AU, 0x80000015U, 0x80000042U})
  {
    QVERIFY(!dedup::isCloudReparseTag(tag));
    QVERIFY(dedup::rejectedReparsePoint(dedup::kFileAttributeReparsePoint, tag,
      dedup::ReparseAccessPolicy::AllowCloudReadTraversal));
  }
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::coherentReadSnapshotDetectsMutation()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  QVERIFY(QDir().mkpath(authorizedRoot));
  const QString filePath = QDir(authorizedRoot).filePath(QStringLiteral("mutable.bin"));
  {
    QFile file(filePath);
    QVERIFY(file.open(QIODevice::WriteOnly));
    const QByteArray block(1024 * 1024, 'a');
    for (int index = 0; index < 4; ++index)
    {
      QCOMPARE(file.write(block), qint64{block.size()});
    }
  }

  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 99U);
  QVERIFY(authorization.allAuthorized());
  auto authorized = openAuthorizedPathForTesting(
    *authorization.snapshot, 0, dedup::nativePath(QStringLiteral("mutable.bin")));
  QVERIFY(authorized.has_value());

  const auto before = authorized->queryOpenedFileIdentity();
  QVERIFY(before.has_value());
  QVERIFY(authorized->rewindOpenedFile().has_value());

  std::vector<std::byte> buffer(std::size_t{64} * 1024U);
  const auto firstRead = authorized->readOpenedFile(std::span<std::byte>(buffer));
  QVERIFY(firstRead.has_value());
  QVERIFY(*firstRead > 0U);

  {
    QFile mutator(filePath);
    QVERIFY(mutator.open(QIODevice::ReadWrite));
    QVERIFY(mutator.seek(2 * 1024 * 1024));
    QCOMPARE(mutator.write(QByteArray(4096, 'b')), qint64{4096});
    QVERIFY(mutator.flush());
  }

  while (true)
  {
    const auto bytesRead = authorized->readOpenedFile(std::span<std::byte>(buffer));
    QVERIFY(bytesRead.has_value());
    if (*bytesRead == 0U)
    {
      break;
    }
  }
  const auto after = authorized->queryOpenedFileIdentity();
  QVERIFY(after.has_value());
  QVERIFY(!dedup::sameContentSnapshot(*before, *after));
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::locatorBindingRejectsFileReplacement()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString parent = QDir(authorizedRoot).filePath(QStringLiteral("parent"));
  const QString original = QDir(parent).filePath(QStringLiteral("original.bin"));
  const QString movedOriginal = QDir(parent).filePath(QStringLiteral("original-moved.bin"));
  QVERIFY(QDir().mkpath(parent));
  QVERIFY(writeFile(original));

  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 101U);
  QVERIFY(authorization.allAuthorized());
  const auto opened = openAuthorizedPathForTesting(
    *authorization.snapshot, 0, dedup::nativePath(QStringLiteral("parent/original.bin")));
  QVERIFY(opened.has_value());
  const dedup::PhysicalFileIdentity originalIdentity = opened->openedIdentity();

  const QString nativeOriginal = QDir::toNativeSeparators(original);
  const QString nativeMovedOriginal = QDir::toNativeSeparators(movedOriginal);
  QVERIFY(MoveFileExW(
    reinterpret_cast<LPCWSTR>(nativeOriginal.utf16()),
    reinterpret_cast<LPCWSTR>(nativeMovedOriginal.utf16()),
    MOVEFILE_WRITE_THROUGH));
  QVERIFY(writeFile(original));

  const auto held = opened->queryOpenedFileIdentity();
  QVERIFY(held.has_value());
  QVERIFY(dedup::samePhysicalFile(originalIdentity, *held));

  const auto rebound = revalidateAuthorizedPathForTesting(*opened, *authorization.snapshot);
  QVERIFY(!rebound.has_value());
  QCOMPARE(rebound.error().code, dedup::FileIdentityErrorCode::PathChangedDuringInspection);
  auto mutationHeadroom = authorization.snapshot->handleBudget()->tryAcquire(
    dedup::authorizedPathMutationHeadroomReservation(*opened, *authorization.snapshot));
  QVERIFY(mutationHeadroom);
  const auto mutation =
    dedup::openAuthorizedPathForMutation(*opened, *authorization.snapshot, mutationHeadroom.lease);
  QVERIFY(!mutation.has_value());
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::locatorBindingRejectsScopeAncestorReplacement()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopeParent = QDir(temporary.path()).filePath(QStringLiteral("scope-parent"));
  const QString oldScopeParent =
    QDir(temporary.path()).filePath(QStringLiteral("scope-parent-old"));
  const QString authorizedRoot = QDir(scopeParent).filePath(QStringLiteral("authorized"));
  const QString filePath = QDir(authorizedRoot).filePath(QStringLiteral("stable.bin"));
  QVERIFY(QDir().mkpath(authorizedRoot));
  QVERIFY(writeFile(filePath));

  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 271U);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot != nullptr);
  const auto opened = openAuthorizedPathForTesting(
    *authorization.snapshot, 0, dedup::nativePath(QStringLiteral("stable.bin")));
  QVERIFY(opened.has_value());

  const bool ancestorMoveSucceeded =
    MoveFileExW(
      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(scopeParent).utf16()),
      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(oldScopeParent).utf16()),
      MOVEFILE_WRITE_THROUGH)
    != FALSE;
  const DWORD ancestorMoveError = ancestorMoveSucceeded ? ERROR_SUCCESS : GetLastError();
  QVERIFY(!ancestorMoveSucceeded);
  QCOMPARE(ancestorMoveError, static_cast<DWORD>(ERROR_ACCESS_DENIED));
  QVERIFY(!QDir(oldScopeParent).exists());

  const auto relocated = dedup::inspectPhysicalFile(dedup::nativePath(filePath));
  QVERIFY(relocated.has_value());
  QVERIFY(dedup::sameContentSnapshot(opened->openedIdentity(), relocated->identity));

  const auto rebound = revalidateAuthorizedPathForTesting(*opened, *authorization.snapshot);
  QVERIFY(rebound.has_value());
  QVERIFY(dedup::sameContentSnapshot(opened->openedIdentity(), *rebound));
#else
  QSKIP("Native-handle scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::locatorBindingRejectsRelativeAncestorReplacement()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString parent = QDir(authorizedRoot).filePath(QStringLiteral("parent"));
  const QString oldParent = QDir(authorizedRoot).filePath(QStringLiteral("parent-old"));
  const QString container = QDir(parent).filePath(QStringLiteral("container"));
  const QString filePath = QDir(container).filePath(QStringLiteral("stable.bin"));
  QVERIFY(QDir().mkpath(container));
  QVERIFY(writeFile(filePath));

  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 307U);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot != nullptr);
  const auto opened = openAuthorizedPathForTesting(
    *authorization.snapshot, 0, dedup::nativePath(QStringLiteral("parent/container/stable.bin")));
  QVERIFY(opened.has_value());
  QCOMPARE(opened->openedAncestorIdentities().size(), std::size_t{3});
  const dedup::PhysicalFileIdentity originalParentIdentity =
    opened->openedAncestorIdentities().at(1);

  const bool parentMoveSucceeded =
    MoveFileExW(
      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(parent).utf16()),
      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(oldParent).utf16()),
      MOVEFILE_WRITE_THROUGH)
    != FALSE;
  const DWORD parentMoveError = parentMoveSucceeded ? ERROR_SUCCESS : GetLastError();
  QVERIFY(!parentMoveSucceeded);
  QCOMPARE(parentMoveError, static_cast<DWORD>(ERROR_ACCESS_DENIED));
  QVERIFY(!QDir(oldParent).exists());

  const auto replacementParent = dedup::inspectPhysicalFile(dedup::nativePath(parent));
  QVERIFY(replacementParent.has_value());
  QVERIFY(dedup::samePhysicalFile(originalParentIdentity, replacementParent->identity));

  const auto rebound = revalidateAuthorizedPathForTesting(*opened, *authorization.snapshot);
  QVERIFY(rebound.has_value());
  QVERIFY(dedup::sameContentSnapshot(opened->openedIdentity(), *rebound));
#else
  QSKIP("Native-handle scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::pathRevalidationRejectsRootSwapAfterInitialProof()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString movedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized-moved"));
  const QString relativeText = QStringLiteral("parent/stable.bin");
  const QString originalPath = QDir(authorizedRoot).filePath(relativeText);
  QVERIFY(QDir().mkpath(QFileInfo(originalPath).absolutePath()));
  QVERIFY(writeFile(originalPath));

  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 353U);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot != nullptr);
  const auto opened =
    openAuthorizedPathForTesting(*authorization.snapshot, 0, dedup::nativePath(relativeText));
  QVERIFY(opened.has_value());

  bool hookInvoked = false;
  bool moveSucceeded = false;
  DWORD moveError = ERROR_SUCCESS;
  bool finalProofInvoked = false;
  dedup::ScopeAuthorizationTestingHooks hooks;
  hooks.afterInitialScopeRevalidation = [&]() {
    hookInvoked = true;
    moveSucceeded = MoveFileExW(
                      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(authorizedRoot).utf16()),
                      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(movedRoot).utf16()),
                      MOVEFILE_WRITE_THROUGH)
                    != FALSE;
    moveError = moveSucceeded ? ERROR_SUCCESS : GetLastError();
  };
  hooks.finalPathScopeLocatorMatches = [&]() {
    finalProofInvoked = true;
    return false;
  };

  const auto rebound =
    revalidateAuthorizedPathForTesting(*opened, *authorization.snapshot, {}, &hooks);
  QVERIFY(hookInvoked);
  QVERIFY(!moveSucceeded);
  QVERIFY(moveError == ERROR_ACCESS_DENIED || moveError == ERROR_SHARING_VIOLATION);
  QVERIFY(QFileInfo::exists(authorizedRoot));
  QVERIFY(!QFileInfo::exists(movedRoot));
  QVERIFY(finalProofInvoked);
  QVERIFY(!rebound.has_value());
  QCOMPARE(rebound.error().code, dedup::FileIdentityErrorCode::PathChangedDuringInspection);
  QVERIFY(QFileInfo::exists(originalPath));
#else
  QSKIP("Native-handle scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::pathRevalidationRejectsContentMutationAfterFinalRootProof()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString relativeText = QStringLiteral("stable.bin");
  const QString filePath = QDir(authorizedRoot).filePath(relativeText);
  QVERIFY(QDir().mkpath(authorizedRoot));
  QVERIFY(writeFile(filePath));

  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 357U);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot != nullptr);
  const auto opened =
    openAuthorizedPathForTesting(*authorization.snapshot, 0, dedup::nativePath(relativeText));
  QVERIFY(opened.has_value());

  bool hookInvoked = false;
  bool mutationSucceeded = false;
  dedup::ScopeAuthorizationTestingHooks hooks;
  hooks.afterFinalPathScopeProofBeforeContentQuery = [&]() {
    hookInvoked = true;
    QFile mutation(filePath);
    mutationSucceeded = mutation.open(QIODevice::WriteOnly | QIODevice::Truncate)
                        && mutation.write("content changed after final root proof") > 0
                        && mutation.flush();
  };
  const auto rebound =
    revalidateAuthorizedPathForTesting(*opened, *authorization.snapshot, {}, &hooks);
  QVERIFY(hookInvoked);
  QVERIFY(mutationSucceeded);
  QVERIFY(!rebound.has_value());
  QCOMPARE(rebound.error().code, dedup::FileIdentityErrorCode::PathChangedDuringInspection);
#else
  QSKIP("Native-handle scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::mutationOpenRejectsRootSwapAfterPathProof()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString movedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized-moved"));
  const QString relativeText = QStringLiteral("parent/stable.bin");
  const QString originalPath = QDir(authorizedRoot).filePath(relativeText);
  QVERIFY(QDir().mkpath(QFileInfo(originalPath).absolutePath()));
  QVERIFY(writeFile(originalPath));

  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 359U);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot != nullptr);
  const auto opened =
    openAuthorizedPathForTesting(*authorization.snapshot, 0, dedup::nativePath(relativeText));
  QVERIFY(opened.has_value());

  bool hookInvoked = false;
  bool moveSucceeded = false;
  DWORD moveError = ERROR_SUCCESS;
  bool finalProofInvoked = false;
  dedup::ScopeAuthorizationTestingHooks hooks;
  hooks.afterPathRevalidationBeforeMutationOpen = [&]() {
    hookInvoked = true;
    moveSucceeded = MoveFileExW(
                      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(authorizedRoot).utf16()),
                      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(movedRoot).utf16()),
                      MOVEFILE_WRITE_THROUGH)
                    != FALSE;
    moveError = moveSucceeded ? ERROR_SUCCESS : GetLastError();
  };
  hooks.finalMutationScopeLocatorMatches = [&]() {
    finalProofInvoked = true;
    return false;
  };

  const qsizetype requiredHeadroom =
    dedup::authorizedPathMutationHeadroomReservation(*opened, *authorization.snapshot);
  auto admission = authorization.snapshot->handleBudget()->tryAcquire(requiredHeadroom);
  QVERIFY(admission);
  const auto mutation = dedup::openAuthorizedPathForMutation(
    *opened, *authorization.snapshot, admission.lease, {}, &hooks);
  QVERIFY(hookInvoked);
  QVERIFY(!moveSucceeded);
  QVERIFY(moveError == ERROR_ACCESS_DENIED || moveError == ERROR_SHARING_VIOLATION);
  QVERIFY(QFileInfo::exists(authorizedRoot));
  QVERIFY(!QFileInfo::exists(movedRoot));
  QVERIFY(finalProofInvoked);
  QVERIFY(!mutation.has_value());
  QCOMPARE(mutation.error().code, dedup::FileIdentityErrorCode::PathChangedDuringInspection);
  QVERIFY(QFileInfo::exists(originalPath));
#else
  QSKIP("Native-handle scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::mutationOpenRejectsPreviouslyReplacedRoot()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString movedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized-moved"));
  const QString parent = QDir(authorizedRoot).filePath(QStringLiteral("parent"));
  const QString container = QDir(parent).filePath(QStringLiteral("container"));
  const QString filePath = QDir(container).filePath(QStringLiteral("stable.bin"));
  QVERIFY(QDir().mkpath(container));
  QVERIFY(writeFile(filePath));

  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 401U);
  QVERIFY(authorization.allAuthorized());
  QVERIFY(authorization.snapshot != nullptr);

  bool rootSwapSucceeded =
    MoveFileExW(
      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(authorizedRoot).utf16()),
      reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(movedRoot).utf16()),
      MOVEFILE_WRITE_THROUGH)
    != FALSE;
  const DWORD swapError = rootSwapSucceeded ? ERROR_SUCCESS : GetLastError();
  if (rootSwapSucceeded)
  {
    rootSwapSucceeded = QDir().mkpath(container) && writeFile(filePath);
  }
  QVERIFY2(rootSwapSucceeded, qPrintable(QString::number(swapError)));
  QVERIFY(QDir(movedRoot).exists());

  // The retained physical root can still open the original object, but its
  // display locator is stale. Mutation must perform a fresh locator-bound
  // scope check and reject it before returning a destructive handle.
  const auto opened = openAuthorizedPathForTesting(
    *authorization.snapshot, 0, dedup::nativePath(QStringLiteral("parent/container/stable.bin")));
  QVERIFY(opened.has_value());

  int observerCalls = 0;
  auto mutationHeadroom = authorization.snapshot->handleBudget()->tryAcquire(
    dedup::authorizedPathMutationHeadroomReservation(*opened, *authorization.snapshot));
  QVERIFY(mutationHeadroom);
  const auto mutation = dedup::openAuthorizedPathForMutation(
    *opened, *authorization.snapshot, mutationHeadroom.lease, [&]() { ++observerCalls; });

  QCOMPARE(observerCalls, 1);
  QVERIFY(!mutation.has_value());
  QCOMPARE(mutation.error().code, dedup::FileIdentityErrorCode::PathChangedDuringInspection);
  const auto rebound = revalidateAuthorizedPathForTesting(*opened, *authorization.snapshot);
  QVERIFY(!rebound.has_value());
#else
  QSKIP("Native-handle scope authorization is Windows-only.");
#endif
}

void ScopeAuthorizationTests::authorizationEpochRejectsMixedSnapshots()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  QVERIFY(QDir().mkpath(authorizedRoot));
  const QString filePath = QDir(authorizedRoot).filePath(QStringLiteral("inside.bin"));
  QVERIFY(writeFile(filePath));

  const dedup::ScopeAuthorizationResult first =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 1U);
  const dedup::ScopeAuthorizationResult second =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 2U);
  QVERIFY(first.allAuthorized());
  QVERIFY(second.allAuthorized());
  const auto path = openAuthorizedPathForTesting(
    *first.snapshot, 0, dedup::nativePath(QStringLiteral("inside.bin")));
  QVERIFY(path.has_value());
  QVERIFY(dedup::authorizedPathMatchesSnapshot(*path, *first.snapshot));
  QVERIFY(!dedup::authorizedPathMatchesSnapshot(*path, *second.snapshot));
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::derivesLocatorAndRejectsUnrelatedAbsolutePath()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  const QString child = QDir(authorizedRoot).filePath(QStringLiteral("CasePreserved.bin"));
  QVERIFY(QDir().mkpath(authorizedRoot));
  QVERIFY(writeFile(child));

  const dedup::ScopeAuthorizationResult authorization =
    dedup::authorizePersistedScopes({authorizedRoot}, {}, 17U);
  QVERIFY(authorization.allAuthorized());
  const auto opened = openAuthorizedPathForTesting(
    *authorization.snapshot, 0, dedup::nativePath(QStringLiteral("CasePreserved.bin")));
  QVERIFY(opened.has_value());
  const auto expected = dedup::parseWindowsAbsoluteLocator(QStringView(child));
  QVERIFY(expected.has_value());
  QCOMPARE(opened->locator(), expected->lexical());

  const auto unrelated =
    openAuthorizedPathForTesting(*authorization.snapshot, 0, dedup::nativePath(child));
  QVERIFY(!unrelated.has_value());
  QCOMPARE(unrelated.error().code, dedup::FileIdentityErrorCode::InvalidPath);
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::rejectsUnsafeAbsoluteAndRelativeIdentitySyntax()
{
#ifdef Q_OS_WIN
  const auto relativeAbsoluteApi = dedup::inspectPhysicalFile(dedup::nativePath("relative.bin"));
  QVERIFY(!relativeAbsoluteApi.has_value());
  QCOMPARE(relativeAbsoluteApi.error().code, dedup::FileIdentityErrorCode::UnsupportedPathSyntax);
  const auto device = dedup::inspectPhysicalFile(dedup::nativePath(QStringLiteral("\\\\.\\NUL")));
  QVERIFY(!device.has_value());
  QCOMPARE(device.error().code, dedup::FileIdentityErrorCode::UnsupportedPathSyntax);
  const auto mutation = dedup::openPhysicalFileForMutation(
    dedup::nativePath(QStringLiteral("C:relative.bin")), dedup::PhysicalFileIdentity{});
  QVERIFY(!mutation.has_value());
  QCOMPARE(mutation.error().code, dedup::FileIdentityErrorCode::UnsupportedPathSyntax);

  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString authorizedRoot = QDir(temporary.path()).filePath(QStringLiteral("authorized"));
  QVERIFY(QDir().mkpath(authorizedRoot));
  const auto root = dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(authorizedRoot));
  QVERIFY(root.has_value());

  const std::array<std::wstring, 5> unsafeComponents{
    L"NUL.txt",
    L"trailing. ",
    std::wstring(1, wchar_t{1}),
    std::wstring(1, wchar_t{0}),
    std::wstring(1, wchar_t{0xd800})};
  for (const std::wstring& component : unsafeComponents)
  {
    const auto opened = dedup::inspectPhysicalChildForRead(*root, std::filesystem::path(component));
    QVERIFY(!opened.has_value());
    QCOMPARE(opened.error().code, dedup::FileIdentityErrorCode::UnsupportedPathSyntax);
  }
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::trailingSeparatorRequiresDirectory()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString filePath = QDir(temporary.path()).filePath(QStringLiteral("file.bin"));
  QVERIFY(writeFile(filePath));
  QVERIFY(dedup::inspectPhysicalFile(dedup::nativePath(filePath)).has_value());

  const auto fileAsDirectory =
    dedup::inspectPhysicalFile(dedup::nativePath(filePath + QLatin1Char('/')));
  QVERIFY(!fileAsDirectory.has_value());
  QCOMPARE(fileAsDirectory.error().code, dedup::FileIdentityErrorCode::UnexpectedObjectType);

  QVERIFY(dedup::inspectPhysicalDirectoryForTraversal(
            dedup::nativePath(temporary.path() + QLatin1Char('/')))
            .has_value());
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::unsupportedCaseInfoFallsBackOnlyOnInsensitiveVolume()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString nested = QDir(temporary.path()).filePath(QStringLiteral("compat/child"));
  QVERIFY(QDir().mkpath(nested));

  dedup::FileInspectionPolicy policy;
  policy.caseSensitivityQueryOverride = [](const std::uintptr_t, bool&, std::uint32_t& error) {
    error = ERROR_INVALID_PARAMETER;
    return false;
  };
  policy.volumeCaseSensitiveLookupQueryOverride =
    [](const std::uintptr_t, bool& supported, std::uint32_t& error) {
      supported = false;
      error = ERROR_SUCCESS;
      return true;
    };
  const auto compatible =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(nested), policy);
  QVERIFY2(compatible.has_value(), "Case-insensitive volume fallback must remain openable.");

  policy.volumeCaseSensitiveLookupQueryOverride =
    [](const std::uintptr_t, bool& supported, std::uint32_t& error) {
      supported = true;
      error = ERROR_SUCCESS;
      return true;
    };
  const auto capableVolume =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(nested), policy);
  QVERIFY(!capableVolume.has_value());
  QCOMPARE(capableVolume.error().code, dedup::FileIdentityErrorCode::MetadataQueryFailed);
  QCOMPARE(capableVolume.error().nativeError, static_cast<std::uint32_t>(ERROR_INVALID_PARAMETER));
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::legacyMetadataFallbackUsesFixedDriveCapabilityAndCannotOpenById()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("legacy/volume/root"));
  QVERIFY(QDir().mkpath(scopePath));

  dedup::FileInspectionPolicy policy;
  policy.informationClassErrorOverride =
    [](const std::uintptr_t, const dedup::FileIdentityOperation operation) {
      return operation == dedup::FileIdentityOperation::QueryAttributesAndTag
               ? std::optional<std::uint32_t>{ERROR_INVALID_PARAMETER}
               : std::nullopt;
    };
  policy.volumeSupportsReparsePointsQueryOverride =
    [](const std::uintptr_t, bool& supported, std::uint32_t& error) {
      supported = false;
      error = ERROR_SUCCESS;
      return true;
    };
  constexpr std::uint64_t kLegacyId = 0x8877665544332211ULL;
  policy.legacyFileInformationQueryOverride = [](
                                                const std::uintptr_t handle,
                                                dedup::LegacyFileInformation& information,
                                                std::uint32_t& error) {
    if (!queryLegacyFileInformationForTest(handle, information, error))
    {
      return false;
    }
    information.fileId = kLegacyId;
    return true;
  };

  const dedup::ScopeAuthorizationResult authorization = dedup::authorizePersistedScopes(
    QStringList{scopePath}, {}, 503U, std::shared_ptr<dedup::OperationHandleBudget>{}, policy);
  QVERIFY(authorization.allAuthorized());
  QCOMPARE(authorization.authorizedScopes().size(), std::size_t{1});
  const dedup::AuthorizedScope& scope = authorization.authorizedScopes().front();
  QCOMPARE(scope.identity().source, dedup::PhysicalFileIdentity::Source::LegacyFileIndex);
  QCOMPARE(
    scope.trashCapability(), dedup::trashCapabilityForLocator(scope.normalizedLocator().lexical()));
  for (std::size_t index = 0U; index < sizeof(kLegacyId); ++index)
  {
    QCOMPARE(
      std::to_integer<std::uint8_t>(scope.identity().fileId[index]),
      static_cast<std::uint8_t>(kLegacyId >> static_cast<unsigned int>(index * 8U)));
  }
  for (std::size_t index = sizeof(kLegacyId); index < scope.identity().fileId.size(); ++index)
  {
    QCOMPARE(std::to_integer<std::uint8_t>(scope.identity().fileId[index]), std::uint8_t{0});
  }

  const auto byId = dedup::inspectPhysicalFileById(scope.openedScope(), scope.identity().fileId);
  QVERIFY(!byId.has_value());
  QCOMPARE(byId.error().code, dedup::FileIdentityErrorCode::MetadataQueryFailed);
  QCOMPARE(byId.error().operation, dedup::FileIdentityOperation::QueryFileId);
  QCOMPARE(byId.error().nativeErrorDomain, dedup::NativeErrorDomain::Win32);
  QCOMPARE(byId.error().nativeError, static_cast<std::uint32_t>(ERROR_NOT_SUPPORTED));

  policy.legacyFileInformationQueryOverride = [](
                                                const std::uintptr_t handle,
                                                dedup::LegacyFileInformation& information,
                                                std::uint32_t& error) {
    if (!queryLegacyFileInformationForTest(handle, information, error))
    {
      return false;
    }
    information.fileId = 0U;
    return true;
  };
  const auto zeroId =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(scopePath), policy);
  QVERIFY(zeroId.has_value());
  QCOMPARE(zeroId->identity.source, dedup::PhysicalFileIdentity::Source::LegacyFileIndex);
  QVERIFY(std::ranges::all_of(zeroId->identity.fileId, [](const std::byte value) {
    return value == std::byte{0};
  }));

  policy.informationClassErrorOverride =
    [](const std::uintptr_t, const dedup::FileIdentityOperation operation) {
      return operation == dedup::FileIdentityOperation::QueryFileId
               ? std::optional<std::uint32_t>{ERROR_INVALID_PARAMETER}
               : std::nullopt;
    };
  const auto fileIdOnly =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(scopePath), policy);
  QVERIFY(fileIdOnly.has_value());
  QCOMPARE(fileIdOnly->identity.source, dedup::PhysicalFileIdentity::Source::LegacyFileIndex);
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::localFixedDriveWithoutReparseSupportIsRecycleCapable()
{
#ifdef Q_OS_WIN
  bool foundLegacyFixedVolume = false;
  for (wchar_t letter = L'A'; letter <= L'Z'; ++letter)
  {
    const wchar_t root[] = {letter, L':', L'\\', L'\0'};
    if (GetDriveTypeW(root) != DRIVE_FIXED)
    {
      continue;
    }
    DWORD fileSystemFlags = 0U;
    if (
      !GetVolumeInformationW(root, nullptr, 0U, nullptr, nullptr, &fileSystemFlags, nullptr, 0U)
      || (fileSystemFlags & FILE_SUPPORTS_REPARSE_POINTS) != 0U)
    {
      continue;
    }
    foundLegacyFixedVolume = true;
    const QString locator = QStringLiteral("%1:/").arg(QChar(letter));
    QCOMPARE(dedup::trashCapabilityForLocator(locator), dedup::TrashCapability::RecycleBin);
  }
  if (!foundLegacyFixedVolume)
  {
    QSKIP("No local fixed volume without reparse-point support is mounted.");
  }
#else
  QSKIP("Windows trash capability classification is only meaningful on Windows.");
#endif
}

void ScopeAuthorizationTests::legacyMetadataFallbackRejectsUnsafeFailures()
{
#ifdef Q_OS_WIN
  QTemporaryDir temporary;
  QVERIFY(temporary.isValid());
  const QString scopePath = QDir(temporary.path()).filePath(QStringLiteral("legacy-denied/root"));
  QVERIFY(QDir().mkpath(scopePath));

  int legacyQueries = 0;
  dedup::FileInspectionPolicy reparseCapable;
  reparseCapable.informationClassErrorOverride =
    [](const std::uintptr_t, const dedup::FileIdentityOperation operation) {
      return operation == dedup::FileIdentityOperation::QueryAttributesAndTag
               ? std::optional<std::uint32_t>{ERROR_INVALID_PARAMETER}
               : std::nullopt;
    };
  reparseCapable.volumeSupportsReparsePointsQueryOverride =
    [](const std::uintptr_t, bool& supported, std::uint32_t& error) {
      supported = true;
      error = ERROR_SUCCESS;
      return true;
    };
  reparseCapable.legacyFileInformationQueryOverride =
    [&legacyQueries](const std::uintptr_t, dedup::LegacyFileInformation&, std::uint32_t&) {
      ++legacyQueries;
      return true;
    };
  const auto capable =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(scopePath), reparseCapable);
  QVERIFY(!capable.has_value());
  QCOMPARE(capable.error().code, dedup::FileIdentityErrorCode::MetadataQueryFailed);
  QCOMPARE(capable.error().nativeError, static_cast<std::uint32_t>(ERROR_INVALID_PARAMETER));
  QCOMPARE(legacyQueries, 0);

  for (const std::uint32_t hardError :
       {std::uint32_t{ERROR_ACCESS_DENIED}, std::uint32_t{ERROR_CRC}})
  {
    int volumeProofs = 0;
    dedup::FileInspectionPolicy hardFailure;
    hardFailure.informationClassErrorOverride =
      [hardError](const std::uintptr_t, const dedup::FileIdentityOperation operation) {
        return operation == dedup::FileIdentityOperation::QueryAttributesAndTag
                 ? std::optional<std::uint32_t>{hardError}
                 : std::nullopt;
      };
    hardFailure.volumeSupportsReparsePointsQueryOverride =
      [&volumeProofs](const std::uintptr_t, bool&, std::uint32_t&) {
        ++volumeProofs;
        return true;
      };
    hardFailure.legacyFileInformationQueryOverride =
      [&legacyQueries](const std::uintptr_t, dedup::LegacyFileInformation&, std::uint32_t&) {
        ++legacyQueries;
        return true;
      };
    const auto denied =
      dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(scopePath), hardFailure);
    QVERIFY(!denied.has_value());
    QCOMPARE(denied.error().nativeError, hardError);
    QCOMPARE(volumeProofs, 0);
    QCOMPARE(legacyQueries, 0);
  }

  dedup::FileInspectionPolicy proofFailure = reparseCapable;
  proofFailure.volumeSupportsReparsePointsQueryOverride =
    [](const std::uintptr_t, bool&, std::uint32_t& error) {
      error = ERROR_ACCESS_DENIED;
      return false;
    };
  const auto unproven =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(scopePath), proofFailure);
  QVERIFY(!unproven.has_value());
  QCOMPARE(unproven.error().nativeError, static_cast<std::uint32_t>(ERROR_ACCESS_DENIED));
  QCOMPARE(legacyQueries, 0);

  dedup::FileInspectionPolicy legacyFailure = reparseCapable;
  legacyFailure.volumeSupportsReparsePointsQueryOverride =
    [](const std::uintptr_t, bool& supported, std::uint32_t& error) {
      supported = false;
      error = ERROR_SUCCESS;
      return true;
    };
  legacyFailure.legacyFileInformationQueryOverride =
    [&legacyQueries](const std::uintptr_t, dedup::LegacyFileInformation&, std::uint32_t& error) {
      ++legacyQueries;
      error = ERROR_IO_DEVICE;
      return false;
    };
  const auto unreadableLegacy =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(scopePath), legacyFailure);
  QVERIFY(!unreadableLegacy.has_value());
  QCOMPARE(unreadableLegacy.error().nativeError, static_cast<std::uint32_t>(ERROR_IO_DEVICE));
  QCOMPARE(legacyQueries, 1);

  dedup::FileInspectionPolicy contradictory = legacyFailure;
  contradictory.legacyFileInformationQueryOverride = [](
                                                       const std::uintptr_t handle,
                                                       dedup::LegacyFileInformation& information,
                                                       std::uint32_t& error) {
    if (!queryLegacyFileInformationForTest(handle, information, error))
    {
      return false;
    }
    information.attributes |= dedup::kFileAttributeReparsePoint;
    return true;
  };
  const auto contradicted =
    dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(scopePath), contradictory);
  QVERIFY(!contradicted.has_value());
  QCOMPARE(contradicted.error().code, dedup::FileIdentityErrorCode::PathChangedDuringInspection);

  auto liveExtended = dedup::inspectPhysicalDirectoryForTraversal(dedup::nativePath(scopePath));
  QVERIFY(liveExtended.has_value());
  QCOMPARE(liveExtended->identity.source, dedup::PhysicalFileIdentity::Source::ExtendedFileId);
  liveExtended->identity.source = dedup::PhysicalFileIdentity::Source::LegacyFileIndex;
  const auto provenanceChanged = dedup::queryPhysicalFileHandle(*liveExtended);
  QVERIFY(!provenanceChanged.has_value());
  QCOMPARE(
    provenanceChanged.error().code, dedup::FileIdentityErrorCode::PathChangedDuringInspection);
#else
  QSKIP("Physical scope authorization is currently implemented for Windows.");
#endif
}

void ScopeAuthorizationTests::remoteLocatorsAreScanOnly()
{
#ifdef Q_OS_WIN
  QCOMPARE(
    dedup::trashCapabilityForLocator(QStringLiteral("\\\\server\\share\\folder")),
    dedup::TrashCapability::ScanOnly);
#else
  QSKIP("Windows trash capability classification is only meaningful on Windows.");
#endif
}

void ScopeAuthorizationTests::localFileStateForCacheProbeHandlesLongPathsAndReparsePoints()
{
#ifdef Q_OS_WIN
  QTemporaryDir root;
  QVERIFY(root.isValid());

  // 1. Real regular file at a native path longer than MAX_PATH (260).
  const auto toExtendedPath = [](const QString& path) {
    const QString native = QDir::toNativeSeparators(path);
    return native.startsWith(QStringLiteral("\\\\?\\")) ? native
                                                        : QStringLiteral("\\\\?\\") + native;
  };
  QString deepDir = root.path();
  QStringList createdDirs;
  const QString segment(55, QLatin1Char('d'));
  for (int depth = 0; depth < 6 && QDir::toNativeSeparators(deepDir).size() <= 270; ++depth)
  {
    deepDir = QDir(deepDir).filePath(segment);
    const QString extendedDir = toExtendedPath(deepDir);
    QVERIFY2(
      CreateDirectoryW(reinterpret_cast<LPCWSTR>(extendedDir.utf16()), nullptr) != FALSE,
      qPrintable(QStringLiteral("CreateDirectoryW failed for %1 (err=%2)")
                   .arg(extendedDir)
                   .arg(GetLastError())));
    createdDirs.push_back(extendedDir);
  }
  const QString longFilePath = QDir(deepDir).filePath(QStringLiteral("probe-long-file.bin"));
  const QString extendedLongFilePath = toExtendedPath(longFilePath);
  const auto cleanupLongPath = qScopeGuard([&]() {
    DeleteFileW(reinterpret_cast<LPCWSTR>(extendedLongFilePath.utf16()));
    for (qsizetype index = createdDirs.size() - 1; index >= 0; --index)
    {
      RemoveDirectoryW(reinterpret_cast<LPCWSTR>(createdDirs.at(index).utf16()));
    }
  });
  QVERIFY2(
    QDir::toNativeSeparators(longFilePath).size() > 260,
    qPrintable(QStringLiteral("Expected >260 char path, got %1")
                 .arg(QDir::toNativeSeparators(longFilePath).size())));
  const HANDLE longHandle = CreateFileW(
    reinterpret_cast<LPCWSTR>(extendedLongFilePath.utf16()),
    GENERIC_WRITE,
    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    nullptr,
    CREATE_ALWAYS,
    FILE_ATTRIBUTE_NORMAL,
    nullptr);
  QVERIFY2(
    longHandle != INVALID_HANDLE_VALUE,
    qPrintable(QStringLiteral("CreateFileW failed (err=%1)").arg(GetLastError())));
  static_cast<void>(CloseHandle(longHandle));

  QCOMPARE(
    dedup::localFileStateForCacheProbe(longFilePath),
    dedup::LocalFileState::RegularFile);
  QCOMPARE(
    dedup::localFileStateForCacheProbe(extendedLongFilePath),
    dedup::LocalFileState::RegularFile);

  // 2. Directory junction returns MissingOrNotRegularFile.
  const QString junctionTarget = QDir(root.path()).filePath(QStringLiteral("junction-target"));
  const QString junctionPath = QDir(root.path()).filePath(QStringLiteral("junction-link"));
  QVERIFY(QDir().mkpath(junctionTarget));
  DWORD junctionError = ERROR_SUCCESS;
  const JunctionCreationStatus junctionStatus =
    createDirectoryJunction(junctionTarget, junctionPath, &junctionError);
  QCOMPARE(junctionStatus, JunctionCreationStatus::Created);
  const ScopedDirectoryJunction junctionGuard(junctionPath, &root);
  QCOMPARE(
    dedup::localFileStateForCacheProbe(junctionPath),
    dedup::LocalFileState::MissingOrNotRegularFile);

  // 3. File symlink (non-cloud reparse point) must not report RegularFile.
  const QString symlinkTarget = QDir(root.path()).filePath(QStringLiteral("symlink-target.bin"));
  const QString symlinkPath = QDir(root.path()).filePath(QStringLiteral("symlink-link.bin"));
  QVERIFY(writeFile(symlinkTarget));
  const QString nativeSymlinkTarget = QDir::toNativeSeparators(symlinkTarget);
  const QString nativeSymlinkPath = QDir::toNativeSeparators(symlinkPath);
  constexpr DWORD kAllowUnprivilegedCreate = 0x2U;
  const BOOLEAN symlinkCreated = CreateSymbolicLinkW(
    reinterpret_cast<LPCWSTR>(nativeSymlinkPath.utf16()),
    reinterpret_cast<LPCWSTR>(nativeSymlinkTarget.utf16()),
    kAllowUnprivilegedCreate);
  if (symlinkCreated == FALSE)
  {
    QSKIP("Unprivileged file symlink creation is unavailable on this host.");
  }
  const auto cleanupSymlink = qScopeGuard([&]() {
    DeleteFileW(reinterpret_cast<LPCWSTR>(nativeSymlinkPath.utf16()));
  });
  const dedup::LocalFileState symlinkState = dedup::localFileStateForCacheProbe(symlinkPath);
  QVERIFY(symlinkState != dedup::LocalFileState::RegularFile);
  QCOMPARE(symlinkState, dedup::LocalFileState::Unknown);
#else
  QSKIP("Windows localFileStateForCacheProbe test is Windows-only.");
#endif
}

QTEST_GUILESS_MAIN(ScopeAuthorizationTests)

#include "ScopeAuthorizationTests.moc"
