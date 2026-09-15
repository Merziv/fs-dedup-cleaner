#pragma once

#include "FileIdentityQt.h"
#include "OperationHandleBudget.h"
#include "WindowsLocator.h"

#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVector>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <utility>
#include <vector>

namespace dedup {

namespace detail {
struct ScopeAuthorizationFactory;
}

enum class PersistedScopeKind : std::uint8_t
{
  Included,
  Excluded,
};

struct PersistedScope
{
  PersistedScopeKind kind{PersistedScopeKind::Included};
  // Kept exactly as persisted. It is a locator only; never use it as authority
  // after startup authorization has produced a PhysicalFileIdentity.
  QString locator;
};

enum class ScopeQuarantineReason : std::uint8_t
{
  InvalidLocator,
  MissingPath,
  NotDirectory,
  ReparsePoint,
  IdentityFailure,
  IntrinsicProtectedPath,
};

class AuthorizedScope final
{
public:
  AuthorizedScope(const AuthorizedScope&) = delete;
  AuthorizedScope& operator=(const AuthorizedScope&) = delete;
  AuthorizedScope(AuthorizedScope&&) noexcept = default;
  AuthorizedScope& operator=(AuthorizedScope&&) noexcept = default;

  [[nodiscard]] PersistedScopeKind kind() const noexcept
  {
    return m_kind;
  }
  [[nodiscard]] const QString& locator() const noexcept
  {
    return m_locator.lexical();
  }
  [[nodiscard]] const NormalizedLocator& normalizedLocator() const noexcept
  {
    return m_locator;
  }
  [[nodiscard]] const PhysicalFileIdentity& identity() const noexcept
  {
    return m_identity;
  }
  [[nodiscard]] const InspectedFile& openedScope() const noexcept
  {
    return *m_openedScope;
  }
  [[nodiscard]] TrashCapability trashCapability() const noexcept
  {
    return m_trashCapability;
  }

private:
  AuthorizedScope(
    PersistedScopeKind kind,
    NormalizedLocator locator,
    PhysicalFileIdentity identity,
    std::shared_ptr<const InspectedFile> openedScope,
    TrashCapability trashCapability)
    : m_kind(kind)
    , m_locator(std::move(locator))
    , m_identity(std::move(identity))
    , m_openedScope(std::move(openedScope))
    , m_trashCapability(trashCapability)
  {}

  friend struct detail::ScopeAuthorizationFactory;
  friend std::expected<AuthorizedPath, FileIdentityError> openAuthorizedPathForRead(
    const ScopeAuthorizationSnapshot& snapshot,
    qsizetype scopeIndex,
    const std::filesystem::path& relativePath,
    OperationHandleBudget::Lease retainedHandleReservation,
    FileContentLeaseMode contentLeaseMode);
  friend std::expected<AuthorizedDirectoryProof, FileIdentityError> openAuthorizedDirectoryProof(
    const ScopeAuthorizationSnapshot& snapshot,
    qsizetype scopeIndex,
    const std::filesystem::path& relativePath,
    OperationHandleBudget::Lease retainedHandleReservation);
  friend std::expected<AuthorizedPath, FileIdentityError> openAuthorizedPathForRead(
    const ScopeAuthorizationSnapshot& snapshot,
    const AuthorizedDirectoryProof& directoryProof,
    const std::filesystem::path& relativePath,
    OperationHandleBudget::Lease retainedHandleReservation,
    FileContentLeaseMode contentLeaseMode);

  PersistedScopeKind m_kind{PersistedScopeKind::Included};
  NormalizedLocator m_locator;
  PhysicalFileIdentity m_identity;
  std::shared_ptr<const InspectedFile> m_openedScope;
  TrashCapability m_trashCapability{TrashCapability::ScanOnly};
};

// A scan/trash authorization epoch and its retained root handles are published
// together. Consumers receive only const access so a mixed scope/epoch view
// cannot be assembled by mutating a live snapshot.
class ScopeAuthorizationSnapshot final
  : public std::enable_shared_from_this<ScopeAuthorizationSnapshot>
{
public:
  ~ScopeAuthorizationSnapshot() noexcept;
  ScopeAuthorizationSnapshot(const ScopeAuthorizationSnapshot&) = delete;
  ScopeAuthorizationSnapshot& operator=(const ScopeAuthorizationSnapshot&) = delete;

  [[nodiscard]] quint64 authorizationEpoch() const noexcept
  {
    return m_authorizationEpoch;
  }
  [[nodiscard]] const std::vector<AuthorizedScope>& authorizedScopes() const noexcept
  {
    return m_authorizedScopes;
  }
  [[nodiscard]] const std::shared_ptr<OperationHandleBudget>& handleBudget() const noexcept
  {
    return m_handleBudget;
  }
  [[nodiscard]] qsizetype retainedHandleReservation() const noexcept
  {
    return m_retainedHandleReservation;
  }

private:
  ScopeAuthorizationSnapshot(
    quint64 authorizationEpoch,
    std::vector<AuthorizedScope> scopes,
    std::shared_ptr<OperationHandleBudget> handleBudget,
    std::vector<OperationHandleBudget::Lease> retainedHandleLeases);

  friend struct detail::ScopeAuthorizationFactory;
  quint64 m_authorizationEpoch = 0;
  std::shared_ptr<OperationHandleBudget> m_handleBudget;
  std::vector<OperationHandleBudget::Lease> m_retainedHandleLeases;
  qsizetype m_retainedHandleReservation = 0;
  std::vector<AuthorizedScope> m_authorizedScopes;
};

// After every traversal worker has joined, an exclusively owned scan snapshot
// may close failed included-root handles and release their exact budget leases.
// Scope indexes remain stable; retired entries retain identity metadata but no
// native handles. Shared snapshots are left untouched and return false.
[[nodiscard]] bool retireFailedIncludedScopeHandlesAfterTraversal(
  const std::shared_ptr<const ScopeAuthorizationSnapshot>& snapshot,
  std::span<const qsizetype> failedScopeIndexes);

struct QuarantinedScope
{
  PersistedScopeKind kind{PersistedScopeKind::Included};
  QString locator;
  ScopeQuarantineReason reason{ScopeQuarantineReason::IdentityFailure};
  QString detail;
  std::optional<PathSyntaxError> syntaxError;
  // Present when handle-based inspection was attempted and failed.
  std::optional<FileIdentityError> identityError;
};

enum class ScopeAuthorizationCompletion : std::uint8_t
{
  Completed,
  Cancelled,
  DeadlineExceeded,
  WorkerOccupied,
  QuarantineOccupied,
  WorkerStartFailed,
  InternalFailure,
};

struct ScopeAuthorizationResult
{
  QVector<QuarantinedScope> quarantinedScopes;
  std::shared_ptr<const ScopeAuthorizationSnapshot> snapshot;
  ScopeAuthorizationCompletion completion{ScopeAuthorizationCompletion::Completed};
  // True only when a non-cooperative native-open worker was retained in the
  // process-wide quarantine so this call could return within its hard bound.
  bool workerQuarantined = false;

  [[nodiscard]] const std::vector<AuthorizedScope>& authorizedScopes() const noexcept
  {
    static const std::vector<AuthorizedScope> empty;
    return snapshot ? snapshot->authorizedScopes() : empty;
  }

  [[nodiscard]] bool allAuthorized() const noexcept
  {
    return completion == ScopeAuthorizationCompletion::Completed && snapshot
           && quarantinedScopes.isEmpty();
  }
};

struct ScopeAuthorizationNativeOpenContext final
{
  qsizetype scopeIndex = -1;
  std::stop_token stopToken;
  std::chrono::steady_clock::time_point deadline;
};

struct ScopeAuthorizationOptions final
{
  static constexpr std::chrono::milliseconds MaximumPlanTimeout{400};
  // Clamp ceiling for off-GUI callers (scan, maintenance, query helper): a
  // saturated volume routinely needs more than the 400 ms GUI budget.
  static constexpr std::chrono::milliseconds MaximumBackgroundPlanTimeout{2000};

  std::stop_token stopToken;
  // Shared ownership is required because a pathologically blocked native-open
  // worker may safely outlive the initiating call.
  std::shared_ptr<const std::atomic_bool> cancellationToken;
  std::chrono::milliseconds planTimeout{MaximumPlanTimeout};
  // Internal bounded revalidation opt-in. General authorization remains
  // nonblocking per scope so a multi-scope plan never waits on leases retained
  // by its own accumulator.
  bool waitForHandleBudget = false;
  // Deterministic test seam invoked on the authorization worker immediately
  // before each admitted scope inspection walk. Captures must own any state
  // they use.
  std::function<void(const ScopeAuthorizationNativeOpenContext&)> beforeNativeOpenForTesting;
};

// Validates persisted scope locators with FileIdentity's anchored, no-follow
// handle walk. Input order is preserved within both result collections.
[[nodiscard]] ScopeAuthorizationResult authorizePersistedScopes(
  const QVector<PersistedScope>& persistedScopes,
  quint64 authorizationEpoch = 0,
  std::shared_ptr<OperationHandleBudget> handleBudget = {});

[[nodiscard]] ScopeAuthorizationResult authorizePersistedScopes(
  const QVector<PersistedScope>& persistedScopes,
  quint64 authorizationEpoch,
  std::shared_ptr<OperationHandleBudget> handleBudget,
  FileInspectionPolicy inspectionPolicy);

// Bounded/cancellable authorization. Only one bounded worker may run at a
// time. A non-cooperative native provider is retained in one process-lifetime
// quarantine; subsequent bounded calls fail closed until it has completed and
// can be joined. The plan timeout is clamped to [0, MaximumBackgroundPlanTimeout]
// and the call returns within that timeout plus 80 ms. The policy's
// reparse-tag span is copied; its test-only callback captures must themselves
// own any state which a quarantined worker may outlive.
[[nodiscard]] ScopeAuthorizationResult authorizePersistedScopes(
  ScopeAuthorizationOptions options,
  const QVector<PersistedScope>& persistedScopes,
  quint64 authorizationEpoch = 0,
  std::shared_ptr<OperationHandleBudget> handleBudget = {},
  FileInspectionPolicy inspectionPolicy = {});

// Convenience startup API. Included scopes are evaluated first, followed by
// excluded scopes, matching the order in the supplied lists.
[[nodiscard]] ScopeAuthorizationResult authorizePersistedScopes(
  const QStringList& includedScopes,
  const QStringList& excludedScopes,
  quint64 authorizationEpoch = 0,
  std::shared_ptr<OperationHandleBudget> handleBudget = {});

[[nodiscard]] ScopeAuthorizationResult authorizePersistedScopes(
  const QStringList& includedScopes,
  const QStringList& excludedScopes,
  quint64 authorizationEpoch,
  std::shared_ptr<OperationHandleBudget> handleBudget,
  FileInspectionPolicy inspectionPolicy);

[[nodiscard]] ScopeAuthorizationResult authorizePersistedScopes(
  ScopeAuthorizationOptions options,
  const QStringList& includedScopes,
  const QStringList& excludedScopes,
  quint64 authorizationEpoch = 0,
  std::shared_ptr<OperationHandleBudget> handleBudget = {},
  FileInspectionPolicy inspectionPolicy = {});

using AuthorizedPathResult = std::expected<AuthorizedPath, FileIdentityError>;
using AuthorizedDirectoryProofResult =
  std::expected<AuthorizedDirectoryProof, FileIdentityError>;

struct ScopeAuthorizationTestingHooks final
{
  // Deterministic namespace-race seams. Production callers leave these empty.
  std::function<void()> afterInitialScopeRevalidation;
  std::function<void()> afterPathRevalidationBeforeMutationOpen;
  std::function<void()> afterFinalPathScopeProofBeforeContentQuery;
  std::function<bool()> finalPathScopeLocatorMatches;
  std::function<bool()> finalMutationScopeLocatorMatches;
};

// Canonical live-handle counts used by admission and post-open validation.
[[nodiscard]] qsizetype nativeHandleCount(const InspectedFile& file) noexcept;
[[nodiscard]] qsizetype absolutePathHandleReservation(const NormalizedLocator& locator) noexcept;
[[nodiscard]] qsizetype absolutePathHandleReservation(QStringView locator) noexcept;
[[nodiscard]] qsizetype
  authorizedPathHandleReservation(const std::filesystem::path& relativePath) noexcept;
[[nodiscard]] qsizetype
  maximumScopeRevalidationHandleReservation(const ScopeAuthorizationSnapshot& snapshot) noexcept;
[[nodiscard]] qsizetype authorizedPathRevalidationHeadroomReservation(
  const AuthorizedPath& path, const ScopeAuthorizationSnapshot& snapshot) noexcept;
[[nodiscard]] qsizetype authorizedPathPhysicalRevalidationHeadroomReservation(
  const AuthorizedPath& path, const ScopeAuthorizationSnapshot& snapshot) noexcept;
[[nodiscard]] qsizetype authorizedPathMutationHeadroomReservation(
  const AuthorizedPath& path, const ScopeAuthorizationSnapshot& snapshot) noexcept;

// Opens relative to the retained root handle. The display/storage locator is
// derived from the authorized root plus the validated relative components, so
// callers cannot bind unrelated path text to an authorized handle.
[[nodiscard]] AuthorizedPathResult openAuthorizedPathForRead(
  const ScopeAuthorizationSnapshot& snapshot,
  qsizetype scopeIndex,
  const std::filesystem::path& relativePath,
  OperationHandleBudget::Lease retainedHandleReservation,
  FileContentLeaseMode contentLeaseMode = FileContentLeaseMode::SharedRead);

// Retains one no-follow parent-directory proof for sibling file opens.  The
// proof is epoch- and scope-bound, owns its exact handle-budget lease, and is
// invalid outside the snapshot that created it.
[[nodiscard]] AuthorizedDirectoryProofResult openAuthorizedDirectoryProof(
  const ScopeAuthorizationSnapshot& snapshot,
  qsizetype scopeIndex,
  const std::filesystem::path& relativePath,
  OperationHandleBudget::Lease retainedHandleReservation);

// Opens relativePath through a retained parent proof, then returns the same
// root-bound AuthorizedPath contract used by the ordinary full anchored walk.
// Callers must still invoke revalidateAuthorizedPathLocator() before accepting
// metadata or publishing content.
[[nodiscard]] AuthorizedPathResult openAuthorizedPathForRead(
  const ScopeAuthorizationSnapshot& snapshot,
  const AuthorizedDirectoryProof& directoryProof,
  const std::filesystem::path& relativePath,
  OperationHandleBudget::Lease retainedHandleReservation,
  FileContentLeaseMode contentLeaseMode = FileContentLeaseMode::SharedRead);

[[nodiscard]] bool authorizedPathMatchesSnapshot(
  const AuthorizedPath& path, const ScopeAuthorizationSnapshot& snapshot) noexcept;

// Reopens the lexical locator from the retained root and requires it to still
// name the same physical object/content snapshot as the held file handle.
[[nodiscard]] PhysicalIdentityResult revalidateAuthorizedPathLocator(
  const AuthorizedPath& path,
  const ScopeAuthorizationSnapshot& snapshot,
  const OperationHandleBudget::Lease& retainedHeadroom,
  const std::function<void()>& peakHandleObserver = {},
  const ScopeAuthorizationTestingHooks* testingHooks = nullptr);

[[nodiscard]] PhysicalIdentityResult revalidateAuthorizedScopeLocator(
  const ScopeAuthorizationSnapshot& snapshot,
  qsizetype scopeIndex,
  const OperationHandleBudget::Lease& retainedHeadroom,
  const std::function<void()>& peakHandleObserver = {});

[[nodiscard]] FileInspectionResult openAuthorizedPathForMutation(
  const AuthorizedPath& path,
  const ScopeAuthorizationSnapshot& snapshot,
  const OperationHandleBudget::Lease& retainedHeadroom,
  const std::function<void()>& peakHandleObserver = {},
  const ScopeAuthorizationTestingHooks* testingHooks = nullptr);

// Only syntactically valid local fixed-drive locators are recycle-capable.
// Reparse-point and extended-file-ID support select the proof route; they do
// not determine whether the Windows shell offers a Recycle Bin.
[[nodiscard]] TrashCapability trashCapabilityForLocator(const QString& locator) noexcept;

// Locator spelling and final-path spelling are intentionally ignored.
[[nodiscard]] bool
  sameAuthorizedScope(const AuthorizedScope& left, const AuthorizedScope& right) noexcept;

// True only when the child's no-follow authorization walk physically passed
// through the parent's retained identity (or both authorize the same object).
[[nodiscard]] bool authorizedScopePhysicallyContains(
  const AuthorizedScope& parent, const AuthorizedScope& child) noexcept;

[[nodiscard]] QString scopeQuarantineReasonName(ScopeQuarantineReason reason);

}  // namespace dedup
