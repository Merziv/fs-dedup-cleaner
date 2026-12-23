#pragma once

#include "OperationContext.h"
#include "TrashJournal.h"

#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVector>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

class DbWriteCoordinator;

namespace dedup {
struct InspectedFile;
class ResourceGovernor;
enum class TrashCapability : std::uint8_t;
}  // namespace dedup

class TrashService final
{
public:
  enum class Boundary : std::uint8_t
  {
    JournalBegun,
    CandidateValidated,
    CandidatePrepared,
    BeforeShellRecycle,
    AfterShellRecycle,
    MovedStateCommitted,
    CachePruned,
    ReconciledStateCommitted,
    OperationFinished,
  };

  enum class NativeHandlePhase : std::uint8_t
  {
    MutationLeaseEstablished,
    CandidateAuthorizationReleased,
  };

  // Full-content reads that happen after strict verification.
  enum class MovementContentHash : std::uint8_t
  {
    SurvivingPeer,
    RecycleDestination,
  };

  // maxFileBytes is empty when Windows has no stored value for the volume.
  struct RecycleBinLimit
  {
    bool disabled = false;
    std::optional<qint64> maxFileBytes;
  };

  enum class RecycleOutcome : std::uint8_t
  {
    Kept,
    Recycled,
    // Windows couldn't use the Recycle Bin and the user allowed the deletion in its question.
    DeletedPermanently,
  };

  struct Request
  {
    QString databasePath;
    std::shared_ptr<DbWriteCoordinator> writeCoordinator;
    QStringList candidatePaths;
    QStringList includedScopes;
    QStringList excludedScopes;
    // Subset of excludedScopes that only denies by path text. Never opened or accepted as a
    // physical authorization root.
    QStringList locatorOnlyExcludedScopes;
    dedup::OperationContext context;
    std::function<void(int, int, const QString&)> progressCallback;
    std::shared_ptr<dedup::ResourceGovernor> resourceGovernor;
    // HWND that owns the Windows question about a permanent deletion. 0 leaves it without an owner.
    quintptr ownerWindow = 0;
    std::function<void()> beforeFirstMutation;
    std::function<void(Boundary)> boundaryObserver;
    std::function<bool(Boundary)> failpoint;
    std::function<void(const QString&)> filesystemOpenObserver;
    // A blocking resolver may be copied into the capability quarantine and outlive this Request, so
    // its captures must own their state.
    std::function<dedup::TrashCapability(const QString&)> scopeCapabilityResolver;
    std::function<RecycleOutcome(const QString&, QString*)> recycleOverrideForTesting;
    std::function<RecycleBinLimit(const QString&)> recycleBinLimitOverrideForTesting;
    // For tests that replace the file right after IFileOperation's PreDeleteItem accepts it.
    // Production leaves this empty. A replacement seen here must stop the operation before the
    // shell changes anything.
    std::function<void()> afterShellPreDeleteAcceptanceForTesting;
    std::function<void()> nativeHandlePeakObserverForTesting;
    std::function<void(NativeHandlePhase, qsizetype, qsizetype)>
      nativeHandlePhaseObserverForTesting;
    // Strict-verification jobs can call this concurrently, so test captures must be thread-safe.
    std::function<void(const QString&)> afterFirstStrictHashForTesting;
    // Movement runs on one thread. These see its content reads and its per-item journal commits (a
    // batched commit reports each item).
    std::function<void(MovementContentHash, const QString&)> movementContentHashObserverForTesting;
    std::function<void(TrashJournal::ItemState)> journalItemWriteObserverForTesting;
  };

  struct Result
  {
    struct StrictVerificationFailure
    {
      enum class Role : std::uint8_t
      {
        MarkedFile,
        SurvivingPeer,
      };

      enum class Reason : std::uint8_t
      {
        Missing,
        CachedRecordInvalid,
        AuthorizationFailed,
        MetadataChanged,
        HashMismatch,
        ReadFailed,
        UnstableSnapshot,
        NoIndependentPeer,
        TooLargeForRecycleBin,
        RecycleBinDisabled,
      };

      QString path;
      Role role = Role::MarkedFile;
      Reason reason = Reason::ReadFailed;
    };

    QString operationId;
    quint64 dataEpoch = 0;
    QStringList movedPaths;
    // Subset of movedPaths.
    QStringList permanentlyDeletedPaths;
    QStringList failedPaths;
    QStringList strictUnsafePaths;
    QStringList staleCachePaths;
    // Group signatures of every cache row the prune removed. Empty when the prune did not run or
    // the signatures could not be captured.
    QStringList prunedGroupKeys;
    QStringList changedCandidatePaths;
    QStringList unstableCandidatePaths;
    QStringList changedSurvivorPaths;
    QStringList unstableSurvivorPaths;
    QStringList noVerifiedSurvivorPaths;
    QStringList notRecyclablePaths;
    QVector<StrictVerificationFailure> strictVerificationFailures;
    QString firstFailurePath;
    QString firstFailureError;
    int unsafeDuplicateCount = 0;
    bool verificationDbUnavailable = false;
    bool cachePruned = false;
    bool journalComplete = true;
    bool cancelled = false;
    bool authorizationInvalid = false;
    bool handleBudgetExceeded = false;
    qsizetype peakLiveHandles = 0;
    qsizetype verificationBatchCount = 0;
    bool simulatedCrash = false;
    std::optional<Boundary> simulatedCrashBoundary;
    QString cachePruneError;
    QString journalError;
  };

  struct RecoveryResult
  {
    bool success = false;
    bool cancelled = false;
    qint64 reconciledItems = 0;
    qint64 rolledBackItems = 0;
    qint64 acknowledgedItems = 0;
    qint64 failedItems = 0;
    QString errorMessage;
  };

  enum class RecoveryPolicy : std::uint8_t
  {
    Automatic,
    AcknowledgeAbsentHistory,
  };

  struct HandleBudgetMetrics
  {
    qsizetype candidatesProcessed = 0;
    qsizetype batchesProcessed = 0;
    qsizetype peakLiveHandles = 0;
    qsizetype processHandleBaseline = 0;
    qsizetype processHandlePeak = 0;
    qsizetype processHandleFinal = 0;
    bool exhausted = false;
  };

  struct HandleBudgetCancellationMetrics
  {
    bool waiterBlocked = false;
    bool cancelled = false;
    qint64 cancellationLatencyMs = -1;
    qsizetype peakLiveHandles = 0;
    qsizetype processHandleBaseline = 0;
    qsizetype processHandleFinal = 0;
  };

  struct RouteHandleBudgetMetrics
  {
    qsizetype requiredHandles = 0;
    qsizetype peakLiveHandles = 0;
    qsizetype processHandleBaseline = 0;
    qsizetype processHandlePeak = 0;
    qsizetype processHandleFinal = 0;
    bool admitted = false;
  };

  TrashService() = delete;

  [[nodiscard]] static constexpr qsizetype maximumLiveHandleBudget() noexcept
  {
    return 1'024;
  }
  [[nodiscard]] static constexpr qsizetype maximumVerificationBatchCandidates() noexcept
  {
    return 64;
  }
  // Uses the same executor and handle accounting as the real verifier, so the 10,000-candidate
  // budget test doesn't depend on this machine's Recycle Bin settings.
  [[nodiscard]] static HandleBudgetMetrics exerciseHandleBudgetForTesting(
    qsizetype candidateCount, qsizetype retainedScopeHandles, qsizetype handlesPerCandidate);
  [[nodiscard]] static HandleBudgetCancellationMetrics
    exerciseDeepHandleBudgetCancellationForTesting();
  [[nodiscard]] static RouteHandleBudgetMetrics exerciseMovementRouteHandleBudgetForTesting(
    qsizetype peerPathHandles,
    qsizetype candidatePathHandles,
    qsizetype scopeProofHandles,
    qsizetype absoluteDestinationHandles,
    qsizetype limit);
  [[nodiscard]] static RouteHandleBudgetMetrics exerciseAuthorizedRouteHandleBudgetForTesting(
    qsizetype pathHandles, qsizetype scopeProofHandles, qsizetype limit);
  [[nodiscard]] static RouteHandleBudgetMetrics exerciseRecycleRouteHandleBudgetForTesting(
    qsizetype peerPathHandles,
    qsizetype stagedPathHandles,
    qsizetype stagedLocatorHandles,
    qsizetype parentHintHandles,
    qsizetype destinationVerificationHandles,
    qsizetype limit);

  // Shared by the shell callback and its replacement-race test. The locator still has to name the
  // held identity and content snapshot.
  [[nodiscard]] static bool shellLocatorMatchesHeldIdentity(
    const QString& locator,
    const dedup::InspectedFile& heldFile,
    const std::function<void()>& peakHandleObserver = {});
  [[nodiscard]] static bool exercisePreDeleteItemForTesting(
    const QString& shellLocator,
    const dedup::InspectedFile& heldFile,
    const std::atomic_bool* cancellationToken = nullptr,
    std::function<void()> afterPreDeleteAcceptanceForTesting = {},
    bool shellWillRecycle = true);
  [[nodiscard]] static bool
    recyclePostconditionMatchesHeldIdentityForTesting(const dedup::InspectedFile& heldFile);
  [[nodiscard]] static QString peerLookupSqlForTesting();
  [[nodiscard]] static bool recycleApartmentAvailableForCurrentThread();

  [[nodiscard]] static Result execute(const Request& request);
  [[nodiscard]] static RecoveryResult recoverIncompleteOperations(
    const QString& databasePath,
    const std::atomic_bool* cancellationToken = nullptr,
    std::shared_ptr<DbWriteCoordinator> writeCoordinator = {},
    std::function<dedup::TrashCapability(const QString&)> capabilityResolver = {},
    std::function<void(const QString&)> filesystemOpenObserver = {},
    RecoveryPolicy policy = RecoveryPolicy::Automatic,
    std::function<void()> afterRecoveryHashForTesting = {});
};
