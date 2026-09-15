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

  struct Request
  {
    QString databasePath;
    std::shared_ptr<DbWriteCoordinator> writeCoordinator;
    QStringList candidatePaths;
    QStringList includedScopes;
    QStringList excludedScopes;
    // A subset of excludedScopes that is enforced lexically and is never
    // opened or accepted as a physical authorization root.
    QStringList locatorOnlyExcludedScopes;
    dedup::OperationContext context;
    std::function<void(int, int, const QString&)> progressCallback;
    std::shared_ptr<dedup::ResourceGovernor> resourceGovernor;
    std::function<void()> beforeFirstMutation;
    std::function<void(Boundary)> boundaryObserver;
    std::function<bool(Boundary)> failpoint;
    std::function<void(const QString&)> filesystemOpenObserver;
    // A blocking injected resolver may be copied into the bounded capability
    // quarantine and outlive this Request. Its captures must own their state.
    std::function<dedup::TrashCapability(const QString&)> scopeCapabilityResolver;
    std::function<bool(const QString&, QString*)> recycleOverrideForTesting;
    // Deterministic characterization seam for replacement immediately after
    // IFileOperation's PreDeleteItem acceptance. Production callers leave this
    // empty; a replacement observed here must fail closed before shell mutation.
    std::function<void()> afterShellPreDeleteAcceptanceForTesting;
    std::function<void()> nativeHandlePeakObserverForTesting;
    std::function<void(NativeHandlePhase, qsizetype, qsizetype)>
      nativeHandlePhaseObserverForTesting;
    // Strict-verification jobs can invoke this concurrently. Test captures
    // must therefore be thread-safe.
    std::function<void(const QString&)> afterFirstStrictHashForTesting;
    // Movement runs on one thread; these observe its content reads and its
    // per-item journal commits (batched commits report each item).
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
      };

      QString path;
      Role role = Role::MarkedFile;
      Reason reason = Reason::ReadFailed;
    };

    QString operationId;
    quint64 dataEpoch = 0;
    QStringList movedPaths;
    QStringList failedPaths;
    QStringList strictUnsafePaths;
    QStringList staleCachePaths;
    // Group signatures of every cache row removed by the prune; empty when the
    // prune did not run or the signatures could not be captured.
    QStringList prunedGroupKeys;
    QStringList changedCandidatePaths;
    QStringList unstableCandidatePaths;
    QStringList changedSurvivorPaths;
    QStringList unstableSurvivorPaths;
    QStringList noVerifiedSurvivorPaths;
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
  // Uses the same bounded executor and handle-accounting primitive as the real
  // verifier. This deterministic fixture keeps the 10,000-candidate budget gate
  // independent from the machine's Recycle Bin configuration.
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

  // Shared by the shell callback and its replacement-race regression. The
  // locator must still name the complete held identity/content snapshot.
  [[nodiscard]] static bool shellLocatorMatchesHeldIdentity(
    const QString& locator,
    const dedup::InspectedFile& heldFile,
    const std::function<void()>& peakHandleObserver = {});
  [[nodiscard]] static bool exercisePreDeleteItemForTesting(
    const QString& shellLocator,
    const dedup::InspectedFile& heldFile,
    const std::atomic_bool* cancellationToken = nullptr,
    std::function<void()> afterPreDeleteAcceptanceForTesting = {});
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
