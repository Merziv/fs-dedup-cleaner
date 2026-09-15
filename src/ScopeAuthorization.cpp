#include "ScopeAuthorization.h"

#include "FileIdentityQt.h"

#include "IntrinsicPathPolicy.h"

#include <QtCore/QStringBuilder>
#include <QtCore/QStringList>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <limits>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace dedup {

namespace detail {

struct ScopeAuthorizationFactory
{
  [[nodiscard]] static AuthorizedScope makeScope(
    const PersistedScopeKind kind,
    NormalizedLocator locator,
    PhysicalFileIdentity identity,
    std::shared_ptr<const InspectedFile> openedScope,
    const TrashCapability trashCapability)
  {
    return AuthorizedScope(
      kind, std::move(locator), std::move(identity), std::move(openedScope), trashCapability);
  }

  [[nodiscard]] static std::shared_ptr<const ScopeAuthorizationSnapshot> makeSnapshot(
    const quint64 authorizationEpoch,
    std::vector<AuthorizedScope> scopes,
    std::shared_ptr<OperationHandleBudget> handleBudget,
    std::vector<OperationHandleBudget::Lease> retainedHandleLeases)
  {
    const auto snapshot =
      std::shared_ptr<ScopeAuthorizationSnapshot>(new ScopeAuthorizationSnapshot(
        authorizationEpoch,
        std::move(scopes),
        std::move(handleBudget),
        std::move(retainedHandleLeases)));
    return snapshot;
  }

  [[nodiscard]] static bool retireFailedIncludedScopeHandlesAfterTraversal(
    const std::shared_ptr<const ScopeAuthorizationSnapshot>& snapshot,
    const std::span<const qsizetype> failedScopeIndexes)
  {
    // The traversal barrier guarantees no worker is reading these entries.
    // Completed scheduler closures may still retain the snapshot itself, so
    // shared ownership of the immutable envelope is not evidence that the
    // failed scope handles remain in use.  The per-scope opened-file ownership
    // check below is the authoritative guard.
    if (
      !snapshot || failedScopeIndexes.empty()
      || snapshot->m_authorizedScopes.size() != snapshot->m_retainedHandleLeases.size())
    {
      return false;
    }

    std::vector<qsizetype> indexes(failedScopeIndexes.begin(), failedScopeIndexes.end());
    std::ranges::sort(indexes);
    indexes.erase(std::unique(indexes.begin(), indexes.end()), indexes.end());

    std::vector<std::shared_ptr<const InspectedFile>> retiredMetadata;
    retiredMetadata.reserve(indexes.size());
    for (const qsizetype index : indexes)
    {
      if (index < 0 || static_cast<std::size_t>(index) >= snapshot->m_authorizedScopes.size())
      {
        return false;
      }
      const AuthorizedScope& scope =
        snapshot->m_authorizedScopes.at(static_cast<std::size_t>(index));
      const OperationHandleBudget::Lease& lease =
        snapshot->m_retainedHandleLeases.at(static_cast<std::size_t>(index));
      if (
        scope.m_kind != PersistedScopeKind::Included || !scope.m_openedScope
        || scope.m_openedScope.use_count() != 1 || lease.count() <= 0
        || nativeHandleCount(*scope.m_openedScope) != lease.count())
      {
        return false;
      }
      auto metadata = std::make_shared<InspectedFile>();
      metadata->ancestorIdentities = scope.m_openedScope->ancestorIdentities;
      metadata->identity = scope.m_openedScope->identity;
      retiredMetadata.push_back(std::move(metadata));
    }

    auto mutableSnapshot = std::const_pointer_cast<ScopeAuthorizationSnapshot>(snapshot);
    for (std::size_t position = 0; position < indexes.size(); ++position)
    {
      const std::size_t index = static_cast<std::size_t>(indexes.at(position));
      AuthorizedScope& scope = mutableSnapshot->m_authorizedScopes.at(index);
      OperationHandleBudget::Lease& lease = mutableSnapshot->m_retainedHandleLeases.at(index);
      const qsizetype releasedHandles = lease.count();
      if (releasedHandles > mutableSnapshot->m_retainedHandleReservation)
      {
        return false;
      }
      // Drop the last shared owner of the native handles while their exact
      // lease still contributes to the budget, then release the lease.
      scope.m_openedScope = std::move(retiredMetadata.at(position));
      lease.release();
      mutableSnapshot->m_retainedHandleReservation -= releasedHandles;
    }
    return true;
  }
};

}  // namespace detail

qsizetype nativeHandleCount(const InspectedFile& file) noexcept
{
  qsizetype count = file.handle.valid() ? 1 : 0;
  count += static_cast<qsizetype>(std::ranges::count_if(
    file.ancestorHandles, [](const NativeFileHandle& handle) { return handle.valid(); }));
  return count;
}

qsizetype absolutePathHandleReservation(const NormalizedLocator& locator) noexcept
{
  const QString& lexical = locator.lexical();
  qsizetype tailOffset = 0;
  if (locator.kind() == NormalizedLocator::Kind::Drive)
  {
    tailOffset = std::min<qsizetype>(3, lexical.size());
  }
  else
  {
    const qsizetype serverEnd = lexical.indexOf(QLatin1Char('/'), 2);
    const qsizetype shareEnd =
      serverEnd < 0 ? -1 : lexical.indexOf(QLatin1Char('/'), serverEnd + 1);
    if (shareEnd < 0)
    {
      return 1;
    }
    tailOffset = shareEnd + 1;
  }

  qsizetype retainedHandles = 1;
  bool inComponent = false;
  for (qsizetype index = tailOffset; index < lexical.size(); ++index)
  {
    const bool separator = lexical.at(index) == QLatin1Char('/');
    if (!separator && !inComponent)
    {
      if (retainedHandles == std::numeric_limits<qsizetype>::max()) return 0;
      ++retainedHandles;
      inComponent = true;
    }
    else if (separator)
    {
      inComponent = false;
    }
  }
  return retainedHandles;
}

qsizetype absolutePathHandleReservation(const QStringView locator) noexcept
{
  const auto normalized = parseWindowsAbsoluteLocator(locator);
  return normalized ? absolutePathHandleReservation(*normalized) : 0;
}

qsizetype authorizedPathHandleReservation(const std::filesystem::path& relativePath) noexcept
{
  if (
    relativePath.empty() || relativePath.is_absolute() || relativePath.has_root_name()
    || relativePath.has_root_directory())
  {
    return 0;
  }
  qsizetype components = 0;
  for (const std::filesystem::path& component : relativePath)
  {
    static_cast<void>(component);
    if (components >= std::numeric_limits<qsizetype>::max() - 1)
    {
      return 0;
    }
    ++components;
  }
  // inspectPhysicalChildForRead retains a duplicate of the authorized root,
  // one handle for each intermediate component, and the final file handle.
  return components > 0 ? components + 1 : 0;
}

qsizetype
  maximumScopeRevalidationHandleReservation(const ScopeAuthorizationSnapshot& snapshot) noexcept
{
  qsizetype maximum = 0;
  for (const AuthorizedScope& scope : snapshot.authorizedScopes())
  {
    maximum = std::max(maximum, nativeHandleCount(scope.openedScope()));
  }
  return maximum;
}

qsizetype authorizedPathRevalidationHeadroomReservation(
  const AuthorizedPath& path, const ScopeAuthorizationSnapshot& snapshot) noexcept
{
  const qsizetype pathHandles = path.retainedHandleReservation();
  const qsizetype scopeHandles = maximumScopeRevalidationHandleReservation(snapshot);
  return pathHandles > 0 && scopeHandles > 0 ? std::max(pathHandles, scopeHandles) : 0;
}

qsizetype authorizedPathPhysicalRevalidationHeadroomReservation(
  const AuthorizedPath& path, const ScopeAuthorizationSnapshot& snapshot) noexcept
{
  const qsizetype relativeHeadroom = authorizedPathRevalidationHeadroomReservation(path, snapshot);
  const qsizetype absoluteHeadroom = absolutePathHandleReservation(path.normalizedLocator());
  return relativeHeadroom > 0 && absoluteHeadroom > 0 ? std::max(relativeHeadroom, absoluteHeadroom)
                                                      : 0;
}

qsizetype authorizedPathMutationHeadroomReservation(
  const AuthorizedPath& path, const ScopeAuthorizationSnapshot& snapshot) noexcept
{
  const qsizetype pathHandles = path.retainedHandleReservation();
  const qsizetype scopeHandles = maximumScopeRevalidationHandleReservation(snapshot);
  if (
    pathHandles <= 0 || scopeHandles <= 0
    || pathHandles > OperationHandleBudget::MaximumHandles - scopeHandles)
  {
    return 0;
  }
  return pathHandles + scopeHandles;
}

namespace {

inline constexpr FileAttributes kFileAttributeDirectory = 0x00000010U;

[[nodiscard]] bool sameAncestorIdentityChain(
  const std::vector<PhysicalFileIdentity>& left,
  const std::vector<PhysicalFileIdentity>& right) noexcept
{
  return left.size() == right.size()
         && std::equal(
           left.cbegin(),
           left.cend(),
           right.cbegin(),
           right.cend(),
           [](const PhysicalFileIdentity& leftIdentity, const PhysicalFileIdentity& rightIdentity) {
             return samePhysicalFile(leftIdentity, rightIdentity)
                    && leftIdentity.source == rightIdentity.source;
           });
}

[[nodiscard]] QString fileIdentityErrorCodeName(const FileIdentityErrorCode code)
{
  switch (code)
  {
    case FileIdentityErrorCode::UnsupportedPlatform:
      return QStringLiteral("UnsupportedPlatform");
    case FileIdentityErrorCode::InvalidPath:
      return QStringLiteral("InvalidPath");
    case FileIdentityErrorCode::UnsupportedPathSyntax:
      return QStringLiteral("UnsupportedPathSyntax");
    case FileIdentityErrorCode::PathNotFound:
      return QStringLiteral("PathNotFound");
    case FileIdentityErrorCode::NativeApiUnavailable:
      return QStringLiteral("NativeApiUnavailable");
    case FileIdentityErrorCode::OpenFailed:
      return QStringLiteral("OpenFailed");
    case FileIdentityErrorCode::MetadataQueryFailed:
      return QStringLiteral("MetadataQueryFailed");
    case FileIdentityErrorCode::FinalPathQueryFailed:
      return QStringLiteral("FinalPathQueryFailed");
    case FileIdentityErrorCode::UnauthorizedReparsePoint:
      return QStringLiteral("UnauthorizedReparsePoint");
    case FileIdentityErrorCode::UnexpectedObjectType:
      return QStringLiteral("UnexpectedObjectType");
    case FileIdentityErrorCode::PathChangedDuringInspection:
      return QStringLiteral("PathChangedDuringInspection");
    case FileIdentityErrorCode::SeekFailed:
      return QStringLiteral("SeekFailed");
    case FileIdentityErrorCode::ReadFailed:
      return QStringLiteral("ReadFailed");
    case FileIdentityErrorCode::RenameFailed:
      return QStringLiteral("RenameFailed");
    case FileIdentityErrorCode::RemoveFailed:
      return QStringLiteral("RemoveFailed");
    case FileIdentityErrorCode::PathChangedAfterMutation:
      return QStringLiteral("PathChangedAfterMutation");
  }
  return QStringLiteral("Unknown");
}

[[nodiscard]] QString fileIdentityOperationName(const FileIdentityOperation operation)
{
  switch (operation)
  {
    case FileIdentityOperation::None:
      return QStringLiteral("None");
    case FileIdentityOperation::NormalizePath:
      return QStringLiteral("NormalizePath");
    case FileIdentityOperation::LoadNativeApi:
      return QStringLiteral("LoadNativeApi");
    case FileIdentityOperation::OpenRoot:
      return QStringLiteral("OpenRoot");
    case FileIdentityOperation::OpenComponent:
      return QStringLiteral("OpenComponent");
    case FileIdentityOperation::QueryAttributesAndTag:
      return QStringLiteral("QueryAttributesAndTag");
    case FileIdentityOperation::QueryFileId:
      return QStringLiteral("QueryFileId");
    case FileIdentityOperation::QueryBasicInfo:
      return QStringLiteral("QueryBasicInfo");
    case FileIdentityOperation::QueryStandardInfo:
      return QStringLiteral("QueryStandardInfo");
    case FileIdentityOperation::QueryFinalPath:
      return QStringLiteral("QueryFinalPath");
    case FileIdentityOperation::OpenRelative:
      return QStringLiteral("OpenRelative");
    case FileIdentityOperation::SeekContent:
      return QStringLiteral("SeekContent");
    case FileIdentityOperation::ReadContent:
      return QStringLiteral("ReadContent");
    case FileIdentityOperation::OpenForMutation:
      return QStringLiteral("OpenForMutation");
    case FileIdentityOperation::RenameByHandle:
      return QStringLiteral("RenameByHandle");
    case FileIdentityOperation::RemoveByHandle:
      return QStringLiteral("RemoveByHandle");
  }
  return QStringLiteral("Unknown");
}

[[nodiscard]] QString nativeErrorDomainName(const NativeErrorDomain domain)
{
  switch (domain)
  {
    case NativeErrorDomain::None:
      return QStringLiteral("None");
    case NativeErrorDomain::Win32:
      return QStringLiteral("Win32");
    case NativeErrorDomain::NtStatus:
      return QStringLiteral("NtStatus");
  }
  return QStringLiteral("Unknown");
}

[[nodiscard]] QString identityFailureDetail(const FileIdentityError& error)
{
  QString detail = QStringLiteral("Physical identity inspection failed (code=")
                   % fileIdentityErrorCodeName(error.code) % QStringLiteral(", operation=")
                   % fileIdentityOperationName(error.operation) % QStringLiteral(", nativeDomain=")
                   % nativeErrorDomainName(error.nativeErrorDomain)
                   % QStringLiteral(", nativeError=") % QString::number(error.nativeError);
  if (error.reparseTag.has_value())
  {
    detail += QStringLiteral(", reparseTag=0x") % QString::number(*error.reparseTag, 16).toUpper();
  }
  detail += QLatin1StringView(").");
  return detail;
}

[[nodiscard]] ScopeQuarantineReason quarantineReason(const FileIdentityError& error) noexcept
{
  switch (error.code)
  {
    case FileIdentityErrorCode::PathNotFound:
      return ScopeQuarantineReason::MissingPath;
    case FileIdentityErrorCode::UnauthorizedReparsePoint:
      return ScopeQuarantineReason::ReparsePoint;
    case FileIdentityErrorCode::UnexpectedObjectType:
      return ScopeQuarantineReason::NotDirectory;
    default:
      return ScopeQuarantineReason::IdentityFailure;
  }
}

[[nodiscard]] QString
  quarantineDetail(const ScopeQuarantineReason reason, const FileIdentityError& error)
{
  switch (reason)
  {
    case ScopeQuarantineReason::IntrinsicProtectedPath:
      return QStringLiteral("This Windows system directory is protected by the application safety policy.");
    case ScopeQuarantineReason::MissingPath:
      return QStringLiteral("The persisted scope path does not exist.");
    case ScopeQuarantineReason::ReparsePoint:
      return QStringLiteral(
        "The persisted scope path is, or traverses, a reparse point; scope reparse points are not "
        "authorized.");
    case ScopeQuarantineReason::NotDirectory:
      return QStringLiteral("The persisted scope path is not a directory.");
    default:
      return identityFailureDetail(error);
  }
}

[[nodiscard]] FileIdentityError
  handleReservationError(const std::filesystem::path& path, const FileIdentityOperation operation)
{
  return FileIdentityError{
    FileIdentityErrorCode::OpenFailed, operation, NativeErrorDomain::None, 0U, path, std::nullopt};
}

[[nodiscard]] bool validHeadroom(
  const ScopeAuthorizationSnapshot& snapshot,
  const OperationHandleBudget::Lease& retainedHeadroom,
  const qsizetype required) noexcept
{
  const std::shared_ptr<OperationHandleBudget>& budget = snapshot.handleBudget();
  return required > 0 && budget && retainedHeadroom.belongsTo(*budget)
         && retainedHeadroom.count() >= required;
}

struct ValidatedScopeLocator final
{
  PhysicalFileIdentity heldIdentity;
  InspectedFile absoluteLocator;
};

using ValidatedScopeLocatorResult = std::expected<ValidatedScopeLocator, FileIdentityError>;

[[nodiscard]] ValidatedScopeLocatorResult openValidatedScopeLocator(
  const ScopeAuthorizationSnapshot& snapshot,
  const qsizetype scopeIndex,
  const OperationHandleBudget::Lease& retainedHeadroom,
  const std::function<void()>& peakHandleObserver)
{
  const auto staleError = [](const std::filesystem::path& path) {
    return FileIdentityError{
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      NativeErrorDomain::None,
      0U,
      path,
      std::nullopt};
  };
  if (scopeIndex < 0 || scopeIndex >= static_cast<qsizetype>(snapshot.authorizedScopes().size()))
  {
    return std::unexpected(staleError(std::filesystem::path{}));
  }
  const AuthorizedScope& scope = snapshot.authorizedScopes().at(scopeIndex);
  const qsizetype requiredHandles = nativeHandleCount(scope.openedScope());
  if (!validHeadroom(snapshot, retainedHeadroom, requiredHandles))
  {
    return std::unexpected(
      handleReservationError(nativePath(scope.locator()), FileIdentityOperation::OpenRelative));
  }
  PhysicalIdentityResult held = queryPhysicalFileHandle(scope.openedScope());
  if (!held)
  {
    return std::unexpected(std::move(held.error()));
  }
  FileInspectionResult reopened =
    inspectPhysicalDirectoryForTraversal(nativePath(scope.normalizedLocator().nativeText()),
      FileInspectionPolicy{.reparseAccess = scope.openedScope().reparseAccess});
  if (!reopened)
  {
    return std::unexpected(std::move(reopened.error()));
  }
  if (peakHandleObserver)
  {
    peakHandleObserver();
  }
  if (
    !samePhysicalFile(scope.identity(), *held) || !samePhysicalFile(*held, reopened->identity)
    || held->source != scope.identity().source
    || reopened->identity.source != scope.identity().source
    || held->finalNormalizedPath != scope.identity().finalNormalizedPath
    || reopened->identity.finalNormalizedPath != scope.identity().finalNormalizedPath
    || !sameAncestorIdentityChain(
      scope.openedScope().ancestorIdentities, reopened->ancestorIdentities)
    || held->deletePending || reopened->identity.deletePending || rejectedReparsePoint(held->attributes, held->reparseTag, scope.openedScope().reparseAccess)
    || rejectedReparsePoint(reopened->identity.attributes, reopened->identity.reparseTag, scope.openedScope().reparseAccess))
  {
    return std::unexpected(staleError(nativePath(scope.locator())));
  }
  return ValidatedScopeLocator{std::move(*held), std::move(*reopened)};
}

[[nodiscard]] bool
  scopeProofStillBound(const AuthorizedScope& scope, const ValidatedScopeLocator& proof)
{
  const PhysicalIdentityResult current = queryPhysicalFileHandle(proof.absoluteLocator);
  return current && samePhysicalFile(scope.identity(), *current)
         && current->source == scope.identity().source
         && current->finalNormalizedPath == scope.identity().finalNormalizedPath
         && !current->deletePending && !rejectedReparsePoint(current->attributes, current->reparseTag, scope.openedScope().reparseAccess);
}

[[nodiscard]] std::expected<NormalizedLocator, FileIdentityError> deriveAuthorizedLocator(
  const NormalizedLocator& rootLocator, const std::filesystem::path& relativePath)
{
  if (
    relativePath.empty() || relativePath.has_root_name() || relativePath.has_root_directory()
    || relativePath.is_absolute())
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::OpenRelative,
        NativeErrorDomain::None,
        0U,
        relativePath,
        std::nullopt});
  }

  QString locator = rootLocator.lexical();
  for (const std::filesystem::path& componentPath : relativePath)
  {
#ifdef Q_OS_WIN
    const QString component = QString::fromStdWString(componentPath.native());
#else
    const QString component = QString::fromStdString(componentPath.string());
#endif
    if (!validateWindowsPathComponent(QStringView(component)))
    {
      return std::unexpected(
        FileIdentityError{
          FileIdentityErrorCode::UnsupportedPathSyntax,
          FileIdentityOperation::OpenRelative,
          NativeErrorDomain::None,
          0U,
          relativePath,
          std::nullopt});
    }
    if (!locator.endsWith(QLatin1Char('/')))
    {
      locator += QLatin1Char('/');
    }
    locator += component;
  }
  const auto normalized = parseWindowsAbsoluteLocator(QStringView(locator));
  if (!normalized)
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::UnsupportedPathSyntax,
        FileIdentityOperation::OpenRelative,
        NativeErrorDomain::None,
        0U,
        relativePath,
        std::nullopt});
  }
  return std::move(*normalized);
}

[[nodiscard]] TrashCapability driveTrashCapabilityForLocator(const QString& locator) noexcept
{
#ifdef Q_OS_WIN
  const auto normalized = parseWindowsAbsoluteLocator(QStringView(locator));
  if (!normalized || normalized->isNetwork())
  {
    return TrashCapability::ScanOnly;
  }
  const QString native = normalized->lexical();
  if (
    native.size() < 3 || !native.at(0).isLetter() || native.at(1) != QLatin1Char(':')
    || (native.at(2) != QLatin1Char('\\') && native.at(2) != QLatin1Char('/')))
  {
    return TrashCapability::ScanOnly;
  }
  const QString root = native.left(2) + QLatin1Char('\\');
  return GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16())) == DRIVE_FIXED
           ? TrashCapability::RecycleBin
           : TrashCapability::ScanOnly;
#else
  static_cast<void>(locator);
  return TrashCapability::ScanOnly;
#endif
}

struct ScopeAuthorizationControl final
{
  const ScopeAuthorizationOptions& options;
  std::stop_token workerStopToken;
  std::chrono::steady_clock::time_point deadline;

  [[nodiscard]] std::optional<ScopeAuthorizationCompletion> interruption() const noexcept
  {
    if (
      options.stopToken.stop_requested()
      || (options.cancellationToken && options.cancellationToken->load(std::memory_order_acquire))
      || workerStopToken.stop_requested())
    {
      return ScopeAuthorizationCompletion::Cancelled;
    }
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return ScopeAuthorizationCompletion::DeadlineExceeded;
    }
    return std::nullopt;
  }
};

void authorizeOne(
  const PersistedScope& persisted,
  std::vector<AuthorizedScope>& authorizedScopes,
  ScopeAuthorizationResult& result,
  const FileInspectionPolicy& inspectionPolicy,
  const qsizetype scopeIndex = -1,
  const ScopeAuthorizationControl* control = nullptr)
{
  const auto normalized = parseWindowsAbsoluteLocator(QStringView(persisted.locator));
  if (!normalized)
  {
    const PathSyntaxError syntaxError = normalized.error();
    result.quarantinedScopes.push_back(
      QuarantinedScope{
        persisted.kind,
        persisted.locator,
        ScopeQuarantineReason::InvalidLocator,
        QStringLiteral("The persisted scope locator is invalid (%1 at UTF-16 offset %2).")
          .arg(pathSyntaxErrorName(syntaxError))
          .arg(syntaxError.offset),
        syntaxError,
        std::nullopt});
    return;
  }

  // This is a persisted/user-supplied scope boundary, so resolve aliases
  // before authorization. Traversal still uses no-follow handles and never
  // treats the classification probe as an authorization grant.
  if (isIntrinsicProtectedRootFilesystemPath(nativePath(normalized->nativeText()), true))
  {
    result.quarantinedScopes.push_back(
      QuarantinedScope{
        persisted.kind,
        persisted.locator,
        ScopeQuarantineReason::IntrinsicProtectedPath,
        QStringLiteral("This Windows system directory is protected by the application safety policy."),
        std::nullopt,
        std::nullopt});
    return;
  }

  if (control != nullptr)
  {
    if (control->interruption())
    {
      return;
    }
    if (control->options.beforeNativeOpenForTesting)
    {
      control->options.beforeNativeOpenForTesting(
        ScopeAuthorizationNativeOpenContext{
          scopeIndex, control->workerStopToken, control->deadline});
    }
    if (control->interruption())
    {
      return;
    }
  }

  FileInspectionResult inspected =
    inspectPhysicalDirectoryForTraversal(nativePath(normalized->nativeText()), inspectionPolicy);
  if (!inspected)
  {
    FileIdentityError error = std::move(inspected.error());
    const ScopeQuarantineReason reason = quarantineReason(error);
    result.quarantinedScopes.push_back(
      QuarantinedScope{
        persisted.kind,
        persisted.locator,
        reason,
        quarantineDetail(reason, error),
        std::nullopt,
        reason == ScopeQuarantineReason::NotDirectory
          ? std::optional<FileIdentityError>{}
          : std::optional<FileIdentityError>{std::move(error)}});
    return;
  }

  auto openedScope = std::make_shared<InspectedFile>(std::move(*inspected));
  PhysicalFileIdentity identity = openedScope->identity;
  if (rejectedReparsePoint(identity.attributes, identity.reparseTag, inspectionPolicy.reparseAccess))
  {
    result.quarantinedScopes.push_back(
      QuarantinedScope{
        persisted.kind,
        persisted.locator,
        ScopeQuarantineReason::ReparsePoint,
        QStringLiteral("The persisted scope path is a reparse point and is not authorized."),
        std::nullopt,
        std::nullopt});
    return;
  }
  if ((identity.attributes & kFileAttributeDirectory) == 0U)
  {
    result.quarantinedScopes.push_back(
      QuarantinedScope{
        persisted.kind,
        persisted.locator,
        ScopeQuarantineReason::NotDirectory,
        QStringLiteral("The persisted scope path is not a directory."),
        std::nullopt,
        std::nullopt});
    return;
  }

  const TrashCapability trashCapability =
    inspectionPolicy.reparseAccess == ReparseAccessPolicy::AllowCloudReadTraversal
      && (isCloudFile(identity.attributes, identity.reparseTag)
          || std::ranges::any_of(openedScope->ancestorIdentities, [](const auto& ancestor) {
               return isCloudFile(ancestor.attributes, ancestor.reparseTag);
             }))
      ? TrashCapability::ScanOnly : trashCapabilityForLocator(normalized->lexical());
  authorizedScopes.push_back(
    detail::ScopeAuthorizationFactory::makeScope(
      persisted.kind,
      std::move(*normalized),
      std::move(identity),
      std::move(openedScope),
      trashCapability));
}

struct ScopeAuthorizationAccumulator final
{
  // Members are destroyed in reverse declaration order. Scope handles must
  // close before the leases which account for them are released.
  std::vector<OperationHandleBudget::Lease> retainedHandleLeases;
  std::vector<AuthorizedScope> authorizedScopes;
};

[[nodiscard]] ScopeAuthorizationResult interruptedAuthorizationResult(
  const ScopeAuthorizationCompletion completion, const bool workerQuarantined = false)
{
  ScopeAuthorizationResult result;
  result.completion = completion;
  result.workerQuarantined = workerQuarantined;
  return result;
}

[[nodiscard]] ScopeAuthorizationResult authorizePersistedScopesImpl(
  const QVector<PersistedScope>& persistedScopes,
  const quint64 authorizationEpoch,
  std::shared_ptr<OperationHandleBudget> handleBudget,
  const FileInspectionPolicy& inspectionPolicy,
  const ScopeAuthorizationControl* control)
{
  ScopeAuthorizationResult result;
  if (!handleBudget)
  {
    handleBudget = std::make_shared<OperationHandleBudget>();
  }
  ScopeAuthorizationAccumulator accumulator;
  accumulator.authorizedScopes.reserve(static_cast<std::size_t>(persistedScopes.size()));
  accumulator.retainedHandleLeases.reserve(static_cast<std::size_t>(persistedScopes.size()));
  result.quarantinedScopes.reserve(persistedScopes.size());
  const auto quarantineAdmission = [&](const PersistedScope& persisted, const QString& detail) {
    result.quarantinedScopes.push_back(
      QuarantinedScope{
        persisted.kind,
        persisted.locator,
        ScopeQuarantineReason::IdentityFailure,
        detail,
        std::nullopt,
        std::nullopt});
  };
  for (qsizetype scopeIndex = 0; scopeIndex < persistedScopes.size(); ++scopeIndex)
  {
    if (control != nullptr)
    {
      if (const auto interruption = control->interruption())
      {
        return interruptedAuthorizationResult(*interruption);
      }
    }

    const PersistedScope& persisted = persistedScopes.at(scopeIndex);
    const auto normalized = parseWindowsAbsoluteLocator(QStringView(persisted.locator));
    if (!normalized)
    {
      authorizeOne(
        persisted, accumulator.authorizedScopes, result, inspectionPolicy, scopeIndex, control);
      if (control != nullptr)
      {
        if (const auto interruption = control->interruption())
        {
          return interruptedAuthorizationResult(*interruption);
        }
      }
      continue;
    }
    const qsizetype theoreticalReservation = absolutePathHandleReservation(*normalized);
    if (theoreticalReservation <= 0)
    {
      quarantineAdmission(
        persisted, QStringLiteral("Scope authorization has an invalid native-handle reservation."));
      continue;
    }
    // A bounded single-scope revalidation may wait for transient operation
    // headroom and is interrupted through the worker stop token. A bounded
    // multi-scope authorization must remain nonblocking: earlier accepted
    // scopes retain their leases in this same accumulator, so waiting for a
    // later scope could otherwise wait on capacity that this operation itself
    // owns until it returns.
    OperationHandleBudget::AcquireResult provisional =
      control != nullptr && control->options.waitForHandleBudget && persistedScopes.size() == 1
        ? handleBudget->acquire(theoreticalReservation, control->workerStopToken)
        : handleBudget->tryAcquire(theoreticalReservation);
    if (!provisional)
    {
      quarantineAdmission(
        persisted,
        QStringLiteral(
          "Scope authorization exceeds the operation's available native-handle reservation."));
      continue;
    }

    const std::size_t authorizedBefore = accumulator.authorizedScopes.size();
    authorizeOne(
      persisted, accumulator.authorizedScopes, result, inspectionPolicy, scopeIndex, control);
    if (control != nullptr)
    {
      if (const auto interruption = control->interruption())
      {
        if (accumulator.authorizedScopes.size() != authorizedBefore)
        {
          accumulator.authorizedScopes.pop_back();
        }
        provisional.lease.release();
        return interruptedAuthorizationResult(*interruption);
      }
    }
    if (accumulator.authorizedScopes.size() == authorizedBefore)
    {
      provisional.lease.release();
      continue;
    }
    const qsizetype exactHandleCount =
      nativeHandleCount(accumulator.authorizedScopes.back().openedScope());
    if (exactHandleCount <= 0 || exactHandleCount > provisional.lease.count())
    {
      accumulator.authorizedScopes.pop_back();
      provisional.lease.release();
      quarantineAdmission(
        persisted,
        QStringLiteral("Scope authorization exceeded its pre-open native-handle reservation."));
      continue;
    }
    OperationHandleBudget::Lease exactLease = provisional.lease.splitOff(exactHandleCount);
    if (!exactLease)
    {
      accumulator.authorizedScopes.pop_back();
      provisional.lease.release();
      quarantineAdmission(
        persisted,
        QStringLiteral("Scope authorization could not retain its exact handle reservation."));
      continue;
    }
    provisional.lease.release();
    accumulator.retainedHandleLeases.push_back(std::move(exactLease));
  }
  if (control != nullptr)
  {
    if (const auto interruption = control->interruption())
    {
      return interruptedAuthorizationResult(*interruption);
    }
  }
  result.snapshot = detail::ScopeAuthorizationFactory::makeSnapshot(
    authorizationEpoch,
    std::move(accumulator.authorizedScopes),
    std::move(handleBudget),
    std::move(accumulator.retainedHandleLeases));
  return result;
}

struct BoundedScopeAuthorizationState final
{
  enum class Disposition : std::uint8_t
  {
    Pending,
    Accepted,
    Abandoned,
  };

  std::mutex mutex;
  std::condition_variable completedCondition;
  Disposition disposition = Disposition::Pending;
  bool resultReady = false;
  bool completed = false;
  std::optional<ScopeAuthorizationResult> result;
};

class BoundedScopeAuthorizationTask final
{
public:
  BoundedScopeAuthorizationTask(
    ScopeAuthorizationOptions options,
    QVector<PersistedScope> persistedScopes,
    const quint64 authorizationEpoch,
    std::shared_ptr<OperationHandleBudget> handleBudget,
    FileInspectionPolicy inspectionPolicy,
    const std::chrono::steady_clock::time_point deadline)
    : m_state(std::make_shared<BoundedScopeAuthorizationState>())
  {
    std::vector<ReparseTag> allowedFinalReparseTags(
      inspectionPolicy.allowedFinalReparseTags.begin(),
      inspectionPolicy.allowedFinalReparseTags.end());
    m_worker = std::jthread([state = m_state,
                             options = std::move(options),
                             persistedScopes = std::move(persistedScopes),
                             authorizationEpoch,
                             handleBudget = std::move(handleBudget),
                             inspectionPolicy = std::move(inspectionPolicy),
                             allowedFinalReparseTags = std::move(allowedFinalReparseTags),
                             deadline](const std::stop_token workerStopToken) mutable {
      inspectionPolicy.allowedFinalReparseTags = allowedFinalReparseTags;
      ScopeAuthorizationResult result;
      try
      {
        const ScopeAuthorizationControl control{options, workerStopToken, deadline};
        result = authorizePersistedScopesImpl(
          persistedScopes, authorizationEpoch, std::move(handleBudget), inspectionPolicy, &control);
      }
      catch (...)
      {
        result = interruptedAuthorizationResult(ScopeAuthorizationCompletion::InternalFailure);
      }

      std::optional<ScopeAuthorizationResult> abandonedResult;
      {
        std::unique_lock lock(state->mutex);
        state->result.emplace(std::move(result));
        state->resultReady = true;
        state->completedCondition.notify_all();
        state->completedCondition.wait(lock, [&]() {
          return state->disposition != BoundedScopeAuthorizationState::Disposition::Pending;
        });
        if (state->disposition == BoundedScopeAuthorizationState::Disposition::Abandoned)
        {
          abandonedResult.emplace(std::move(*state->result));
          state->result.reset();
        }
      }

      // A rejected result may own redirector/provider handles and their exact
      // budget leases. Dispose it on the bounded worker before publishing
      // completion, so caller-side cancellation never blocks in CloseHandle.
      abandonedResult.reset();
      {
        const std::lock_guard lock(state->mutex);
        state->completed = true;
      }
      state->completedCondition.notify_all();
    });
  }

  BoundedScopeAuthorizationTask(const BoundedScopeAuthorizationTask&) = delete;
  BoundedScopeAuthorizationTask& operator=(const BoundedScopeAuthorizationTask&) = delete;

  [[nodiscard]] bool completed() const
  {
    const std::lock_guard lock(m_state->mutex);
    return m_state->completed;
  }

  [[nodiscard]] bool resultReady() const
  {
    const std::lock_guard lock(m_state->mutex);
    return m_state->resultReady;
  }

  [[nodiscard]] bool
    waitUntilResultReady(const std::chrono::steady_clock::time_point deadline) const
  {
    std::unique_lock lock(m_state->mutex);
    return m_state->completedCondition.wait_until(
      lock, deadline, [&]() { return m_state->resultReady || m_state->completed; });
  }

  [[nodiscard]] bool waitUntilCompleted(const std::chrono::steady_clock::time_point deadline) const
  {
    std::unique_lock lock(m_state->mutex);
    return m_state->completedCondition.wait_until(
      lock, deadline, [&]() { return m_state->completed; });
  }

  void notify() const
  {
    m_state->completedCondition.notify_all();
  }

  void requestStopAndCancelSynchronousIo() noexcept
  {
    m_worker.request_stop();
#ifdef Q_OS_WIN
    if (m_worker.joinable())
    {
      static_cast<void>(CancelSynchronousIo(m_worker.native_handle()));
    }
#endif
    notify();
  }

  void abandon() noexcept
  {
    {
      const std::lock_guard lock(m_state->mutex);
      if (m_state->disposition == BoundedScopeAuthorizationState::Disposition::Pending)
      {
        m_state->disposition = BoundedScopeAuthorizationState::Disposition::Abandoned;
      }
    }
    m_state->completedCondition.notify_all();
  }

  [[nodiscard]] ScopeAuthorizationResult takeResult()
  {
    ScopeAuthorizationResult result;
    {
      const std::lock_guard lock(m_state->mutex);
      if (
        !m_state->resultReady || !m_state->result
        || m_state->disposition != BoundedScopeAuthorizationState::Disposition::Pending)
      {
        return interruptedAuthorizationResult(ScopeAuthorizationCompletion::InternalFailure);
      }
      result = std::move(*m_state->result);
      m_state->result.reset();
      m_state->disposition = BoundedScopeAuthorizationState::Disposition::Accepted;
    }
    m_state->completedCondition.notify_all();
    return result;
  }

  [[nodiscard]] const std::shared_ptr<BoundedScopeAuthorizationState>& state() const noexcept
  {
    return m_state;
  }

private:
  std::shared_ptr<BoundedScopeAuthorizationState> m_state;
  std::jthread m_worker;
};

class ScopeAuthorizationTaskQuarantine final
{
public:
  enum class Admission : std::uint8_t
  {
    Admitted,
    WorkerOccupied,
    QuarantineOccupied,
  };

  [[nodiscard]] Admission
    tryBegin(std::unique_ptr<BoundedScopeAuthorizationTask>& completedQuarantine)
  {
    const std::lock_guard lock(m_mutex);
    if (m_callInProgress)
    {
      return Admission::WorkerOccupied;
    }
    if (m_quarantinedTask)
    {
      if (!m_quarantinedTask->completed())
      {
        return Admission::QuarantineOccupied;
      }
      completedQuarantine = std::move(m_quarantinedTask);
    }
    m_callInProgress = true;
    return Admission::Admitted;
  }

  void finish() noexcept
  {
    const std::lock_guard lock(m_mutex);
    m_callInProgress = false;
  }

  void quarantine(std::unique_ptr<BoundedScopeAuthorizationTask> task) noexcept
  {
    const std::lock_guard lock(m_mutex);
    if (!m_quarantinedTask)
    {
      m_quarantinedTask = std::move(task);
    }
    m_callInProgress = false;
  }

private:
  std::mutex m_mutex;
  bool m_callInProgress = false;
  std::unique_ptr<BoundedScopeAuthorizationTask> m_quarantinedTask;
};

[[nodiscard]] ScopeAuthorizationTaskQuarantine& scopeAuthorizationTaskQuarantine()
{
  // Intentionally process-lifetime storage: destroying a jthread which is
  // blocked in a defective redirector/driver would make process shutdown
  // unbounded. The single slot bounds every retained handle and lease.
  static auto* const quarantine = new ScopeAuthorizationTaskQuarantine;
  return *quarantine;
}

class ScopeAuthorizationAdmissionGuard final
{
public:
  explicit ScopeAuthorizationAdmissionGuard(ScopeAuthorizationTaskQuarantine& quarantine) noexcept
    : m_quarantine(quarantine)
  {}

  ~ScopeAuthorizationAdmissionGuard()
  {
    if (m_active)
    {
      m_quarantine.finish();
    }
  }

  void release() noexcept
  {
    m_active = false;
  }

private:
  ScopeAuthorizationTaskQuarantine& m_quarantine;
  bool m_active = true;
};

[[nodiscard]] std::optional<ScopeAuthorizationCompletion> requestedAuthorizationInterruption(
  const ScopeAuthorizationOptions& options,
  const std::chrono::steady_clock::time_point deadline) noexcept
{
  if (
    options.stopToken.stop_requested()
    || (options.cancellationToken && options.cancellationToken->load(std::memory_order_acquire)))
  {
    return ScopeAuthorizationCompletion::Cancelled;
  }
  if (std::chrono::steady_clock::now() >= deadline)
  {
    return ScopeAuthorizationCompletion::DeadlineExceeded;
  }
  return std::nullopt;
}

[[nodiscard]] std::chrono::milliseconds
  boundedAuthorizationTimeout(const std::chrono::milliseconds requested) noexcept
{
  return std::clamp(
    requested,
    std::chrono::milliseconds::zero(),
    ScopeAuthorizationOptions::MaximumBackgroundPlanTimeout);
}

}  // namespace

ScopeAuthorizationSnapshot::ScopeAuthorizationSnapshot(
  const quint64 authorizationEpoch,
  std::vector<AuthorizedScope> scopes,
  std::shared_ptr<OperationHandleBudget> handleBudget,
  std::vector<OperationHandleBudget::Lease> retainedHandleLeases)
  : m_authorizationEpoch(authorizationEpoch)
  , m_handleBudget(std::move(handleBudget))
  , m_retainedHandleLeases(std::move(retainedHandleLeases))
  , m_authorizedScopes(std::move(scopes))
{
  for (const OperationHandleBudget::Lease& lease : m_retainedHandleLeases)
  {
    if (
      lease.count() > 0
      && m_retainedHandleReservation <= std::numeric_limits<qsizetype>::max() - lease.count())
    {
      m_retainedHandleReservation += lease.count();
    }
  }
}

ScopeAuthorizationSnapshot::~ScopeAuthorizationSnapshot() noexcept
{
  // Native scope handles must close while their reservation still contributes
  // to the shared operation budget. Releasing in the opposite order creates a
  // window where a new operation can exceed the process handle ceiling.
  m_authorizedScopes.clear();
  m_retainedHandleLeases.clear();
  m_retainedHandleReservation = 0;
}

bool retireFailedIncludedScopeHandlesAfterTraversal(
  const std::shared_ptr<const ScopeAuthorizationSnapshot>& snapshot,
  const std::span<const qsizetype> failedScopeIndexes)
{
  return detail::ScopeAuthorizationFactory::retireFailedIncludedScopeHandlesAfterTraversal(
    snapshot, failedScopeIndexes);
}

ScopeAuthorizationResult authorizePersistedScopes(
  const QVector<PersistedScope>& persistedScopes,
  const quint64 authorizationEpoch,
  std::shared_ptr<OperationHandleBudget> handleBudget)
{
  return authorizePersistedScopes(persistedScopes, authorizationEpoch, std::move(handleBudget), {});
}

ScopeAuthorizationResult authorizePersistedScopes(
  const QVector<PersistedScope>& persistedScopes,
  const quint64 authorizationEpoch,
  std::shared_ptr<OperationHandleBudget> handleBudget,
  const FileInspectionPolicy inspectionPolicy)
{
  return authorizePersistedScopesImpl(
    persistedScopes, authorizationEpoch, std::move(handleBudget), inspectionPolicy, nullptr);
}

ScopeAuthorizationResult authorizePersistedScopes(
  ScopeAuthorizationOptions options,
  const QVector<PersistedScope>& persistedScopes,
  const quint64 authorizationEpoch,
  std::shared_ptr<OperationHandleBudget> handleBudget,
  FileInspectionPolicy inspectionPolicy)
{
  using Clock = std::chrono::steady_clock;
  constexpr auto kCancellationGrace = std::chrono::milliseconds{75};
  constexpr auto kCompletionPoll = std::chrono::milliseconds{5};
  // Hard return follows the effective plan timeout so a 400 ms GUI call still
  // returns by 480 ms while a background call may use its longer budget.
  constexpr auto kHardReturnSlack = std::chrono::milliseconds{80};

  const Clock::time_point startedAt = Clock::now();
  const std::chrono::milliseconds planTimeout = boundedAuthorizationTimeout(options.planTimeout);
  const Clock::time_point deadline = startedAt + planTimeout;

  ScopeAuthorizationTaskQuarantine& quarantine = scopeAuthorizationTaskQuarantine();
  std::unique_ptr<BoundedScopeAuthorizationTask> completedQuarantine;
  switch (quarantine.tryBegin(completedQuarantine))
  {
    case ScopeAuthorizationTaskQuarantine::Admission::WorkerOccupied:
      return interruptedAuthorizationResult(ScopeAuthorizationCompletion::WorkerOccupied);
    case ScopeAuthorizationTaskQuarantine::Admission::QuarantineOccupied:
      return interruptedAuthorizationResult(ScopeAuthorizationCompletion::QuarantineOccupied);
    case ScopeAuthorizationTaskQuarantine::Admission::Admitted:
      break;
  }
  ScopeAuthorizationAdmissionGuard admissionGuard(quarantine);
  // A quarantined task is joined only after its completion flag is published.
  completedQuarantine.reset();

  if (const auto interruption = requestedAuthorizationInterruption(options, deadline))
  {
    return interruptedAuthorizationResult(*interruption);
  }

  std::unique_ptr<BoundedScopeAuthorizationTask> task;
  try
  {
    task = std::make_unique<BoundedScopeAuthorizationTask>(
      options,
      persistedScopes,
      authorizationEpoch,
      std::move(handleBudget),
      std::move(inspectionPolicy),
      deadline);
  }
  catch (...)
  {
    return interruptedAuthorizationResult(ScopeAuthorizationCompletion::WorkerStartFailed);
  }

  const std::shared_ptr<BoundedScopeAuthorizationState> taskState = task->state();
  std::stop_callback stopWake(
    options.stopToken, [taskState]() { taskState->completedCondition.notify_all(); });

  std::optional<ScopeAuthorizationCompletion> interruption;
  while (!task->resultReady())
  {
    interruption = requestedAuthorizationInterruption(options, deadline);
    if (interruption)
    {
      break;
    }
    const Clock::time_point nextPoll = std::min(deadline, Clock::now() + kCompletionPoll);
    static_cast<void>(task->waitUntilResultReady(nextPoll));
  }
  if (!interruption && task->resultReady())
  {
    ScopeAuthorizationResult result = task->takeResult();
    task.reset();
    return result;
  }

  if (!interruption)
  {
    interruption = requestedAuthorizationInterruption(options, deadline);
  }
  const ScopeAuthorizationCompletion completion =
    interruption.value_or(ScopeAuthorizationCompletion::DeadlineExceeded);
  task->abandon();
  const Clock::time_point hardReturnDeadline =
    std::min(startedAt + planTimeout + kHardReturnSlack, Clock::now() + kCancellationGrace);
  while (!task->completed() && Clock::now() < hardReturnDeadline)
  {
    task->requestStopAndCancelSynchronousIo();
    static_cast<void>(
      task->waitUntilCompleted(std::min(hardReturnDeadline, Clock::now() + kCompletionPoll)));
  }
  if (task->completed())
  {
    task.reset();
    return interruptedAuthorizationResult(completion);
  }

  quarantine.quarantine(std::move(task));
  admissionGuard.release();
  return interruptedAuthorizationResult(completion, true);
}

ScopeAuthorizationResult authorizePersistedScopes(
  const QStringList& includedScopes,
  const QStringList& excludedScopes,
  const quint64 authorizationEpoch,
  std::shared_ptr<OperationHandleBudget> handleBudget)
{
  return authorizePersistedScopes(
    includedScopes, excludedScopes, authorizationEpoch, std::move(handleBudget), {});
}

ScopeAuthorizationResult authorizePersistedScopes(
  const QStringList& includedScopes,
  const QStringList& excludedScopes,
  const quint64 authorizationEpoch,
  std::shared_ptr<OperationHandleBudget> handleBudget,
  const FileInspectionPolicy inspectionPolicy)
{
  QVector<PersistedScope> persisted;
  persisted.reserve(includedScopes.size() + excludedScopes.size());
  for (const QString& locator : includedScopes)
  {
    persisted.push_back(PersistedScope{PersistedScopeKind::Included, locator});
  }
  for (const QString& locator : excludedScopes)
  {
    persisted.push_back(PersistedScope{PersistedScopeKind::Excluded, locator});
  }
  return authorizePersistedScopes(
    persisted, authorizationEpoch, std::move(handleBudget), inspectionPolicy);
}

ScopeAuthorizationResult authorizePersistedScopes(
  ScopeAuthorizationOptions options,
  const QStringList& includedScopes,
  const QStringList& excludedScopes,
  const quint64 authorizationEpoch,
  std::shared_ptr<OperationHandleBudget> handleBudget,
  FileInspectionPolicy inspectionPolicy)
{
  QVector<PersistedScope> persisted;
  persisted.reserve(includedScopes.size() + excludedScopes.size());
  for (const QString& locator : includedScopes)
  {
    persisted.push_back(PersistedScope{PersistedScopeKind::Included, locator});
  }
  for (const QString& locator : excludedScopes)
  {
    persisted.push_back(PersistedScope{PersistedScopeKind::Excluded, locator});
  }
  return authorizePersistedScopes(
    std::move(options),
    persisted,
    authorizationEpoch,
    std::move(handleBudget),
    std::move(inspectionPolicy));
}

AuthorizedPathResult openAuthorizedPathForRead(
  const ScopeAuthorizationSnapshot& snapshot,
  const qsizetype scopeIndex,
  const std::filesystem::path& relativePath,
  OperationHandleBudget::Lease retainedHandleReservation,
  const FileContentLeaseMode contentLeaseMode)
{
  if (scopeIndex < 0 || static_cast<std::size_t>(scopeIndex) >= snapshot.authorizedScopes().size())
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::OpenRelative,
        NativeErrorDomain::None,
        0U,
        relativePath,
        std::nullopt});
  }
  std::shared_ptr<const ScopeAuthorizationSnapshot> authorizationSnapshot =
    snapshot.weak_from_this().lock();
  if (!authorizationSnapshot)
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::OpenRelative,
        NativeErrorDomain::None,
        0U,
        relativePath,
        std::nullopt});
  }
  const AuthorizedScope& scope =
    snapshot.authorizedScopes().at(static_cast<std::size_t>(scopeIndex));
  if (scope.kind() != PersistedScopeKind::Included)
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::OpenRelative,
        NativeErrorDomain::None,
        0U,
        relativePath,
        std::nullopt});
  }

  const auto locator = deriveAuthorizedLocator(scope.normalizedLocator(), relativePath);
  if (!locator)
  {
    return std::unexpected(locator.error());
  }
  const qsizetype requiredHandles = authorizedPathHandleReservation(relativePath);
  const std::shared_ptr<OperationHandleBudget>& handleBudget = snapshot.handleBudget();
  if (
    requiredHandles <= 0 || !handleBudget || !retainedHandleReservation.belongsTo(*handleBudget)
    || retainedHandleReservation.count() != requiredHandles)
  {
    return std::unexpected(
      handleReservationError(relativePath, FileIdentityOperation::OpenRelative));
  }

  FileInspectionResult opened = inspectPhysicalChildForRead(
    scope.openedScope(), relativePath, {}, contentLeaseMode);
  if (!opened)
  {
    return std::unexpected(std::move(opened.error()));
  }
  if (nativeHandleCount(*opened) != requiredHandles)
  {
    return std::unexpected(
      handleReservationError(relativePath, FileIdentityOperation::OpenRelative));
  }
  return AuthorizedPath(
    std::move(*locator),
    relativePath,
    std::move(*opened),
    std::move(authorizationSnapshot),
    scope.m_openedScope,
    std::move(retainedHandleReservation),
    scope.trashCapability(),
    snapshot.authorizationEpoch(),
    scopeIndex,
    contentLeaseMode);
}

AuthorizedDirectoryProofResult openAuthorizedDirectoryProof(
  const ScopeAuthorizationSnapshot& snapshot,
  const qsizetype scopeIndex,
  const std::filesystem::path& relativePath,
  OperationHandleBudget::Lease retainedHandleReservation)
{
  if (
    scopeIndex < 0 || static_cast<std::size_t>(scopeIndex) >= snapshot.authorizedScopes().size()
    || relativePath.empty() || relativePath.is_absolute() || relativePath.has_root_name()
    || relativePath.has_root_directory())
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::OpenRelative,
        NativeErrorDomain::None,
        0U,
        relativePath,
        std::nullopt});
  }
  std::shared_ptr<const ScopeAuthorizationSnapshot> authorizationSnapshot =
    snapshot.weak_from_this().lock();
  if (!authorizationSnapshot)
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::OpenRelative,
        NativeErrorDomain::None,
        0U,
        relativePath,
        std::nullopt});
  }
  const AuthorizedScope& scope = snapshot.authorizedScopes().at(scopeIndex);
  if (scope.kind() != PersistedScopeKind::Included)
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::OpenRelative,
        NativeErrorDomain::None,
        0U,
        relativePath,
        std::nullopt});
  }
  const auto locator = deriveAuthorizedLocator(scope.normalizedLocator(), relativePath);
  if (!locator)
  {
    return std::unexpected(locator.error());
  }
  const qsizetype requiredHandles = authorizedPathHandleReservation(relativePath);
  const std::shared_ptr<OperationHandleBudget>& handleBudget = snapshot.handleBudget();
  if (
    requiredHandles <= 0 || !handleBudget || !retainedHandleReservation.belongsTo(*handleBudget)
    || retainedHandleReservation.count() != requiredHandles)
  {
    return std::unexpected(
      handleReservationError(relativePath, FileIdentityOperation::OpenRelative));
  }
  FileInspectionResult opened =
    inspectPhysicalDirectoryChildForTraversal(scope.openedScope(), relativePath);
  if (!opened)
  {
    return std::unexpected(std::move(opened.error()));
  }
  if (nativeHandleCount(*opened) != requiredHandles)
  {
    return std::unexpected(
      handleReservationError(relativePath, FileIdentityOperation::OpenRelative));
  }
  return AuthorizedDirectoryProof(
    relativePath,
    std::move(*opened),
    std::move(authorizationSnapshot),
    std::move(retainedHandleReservation),
    snapshot.authorizationEpoch(),
    scopeIndex);
}

AuthorizedPathResult openAuthorizedPathForRead(
  const ScopeAuthorizationSnapshot& snapshot,
  const AuthorizedDirectoryProof& directoryProof,
  const std::filesystem::path& relativePath,
  OperationHandleBudget::Lease retainedHandleReservation,
  const FileContentLeaseMode contentLeaseMode)
{
  if (
    directoryProof.m_authorizationSnapshot.get() != &snapshot
    || directoryProof.authorizationEpoch() != snapshot.authorizationEpoch()
    || directoryProof.scopeIndex() < 0
    || static_cast<std::size_t>(directoryProof.scopeIndex())
         >= snapshot.authorizedScopes().size()
    || relativePath.empty() || relativePath.is_absolute() || relativePath.has_root_name()
    || relativePath.has_root_directory()
    || relativePath.parent_path() != directoryProof.relativePath()
    || relativePath.filename().empty())
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::OpenRelative,
        NativeErrorDomain::None,
        0U,
        relativePath,
        std::nullopt});
  }
  const AuthorizedScope& scope =
    snapshot.authorizedScopes().at(directoryProof.scopeIndex());
  if (scope.kind() != PersistedScopeKind::Included)
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::OpenRelative,
        NativeErrorDomain::None,
        0U,
        relativePath,
        std::nullopt});
  }
  const auto locator = deriveAuthorizedLocator(scope.normalizedLocator(), relativePath);
  if (!locator)
  {
    return std::unexpected(locator.error());
  }
  const qsizetype requiredHandles = authorizedPathHandleReservation(relativePath);
  const std::shared_ptr<OperationHandleBudget>& handleBudget = snapshot.handleBudget();
  if (
    requiredHandles <= 0 || !handleBudget || !retainedHandleReservation.belongsTo(*handleBudget)
    || retainedHandleReservation.count() != requiredHandles)
  {
    return std::unexpected(
      handleReservationError(relativePath, FileIdentityOperation::OpenRelative));
  }
  FileInspectionResult opened = inspectPhysicalChildForReadFromDirectoryProof(
    scope.openedScope(),
    directoryProof.openedDirectory(),
    relativePath.filename(),
    {},
    contentLeaseMode);
  if (!opened)
  {
    return std::unexpected(std::move(opened.error()));
  }
  if (nativeHandleCount(*opened) != requiredHandles)
  {
    return std::unexpected(
      handleReservationError(relativePath, FileIdentityOperation::OpenRelative));
  }
  return AuthorizedPath(
    std::move(*locator),
    relativePath,
    std::move(*opened),
    directoryProof.m_authorizationSnapshot,
    scope.m_openedScope,
    std::move(retainedHandleReservation),
    scope.trashCapability(),
    snapshot.authorizationEpoch(),
    directoryProof.scopeIndex(),
    contentLeaseMode);
}

bool authorizedPathMatchesSnapshot(
  const AuthorizedPath& path, const ScopeAuthorizationSnapshot& snapshot) noexcept
{
  if (
    path.authorizationEpoch() != snapshot.authorizationEpoch() || path.scopeIndex() < 0
    || path.scopeIndex() >= static_cast<qsizetype>(snapshot.authorizedScopes().size()))
  {
    return false;
  }
  const AuthorizedScope& scope = snapshot.authorizedScopes().at(path.scopeIndex());
  return path.m_authorizationSnapshot.get() == &snapshot
         && scope.kind() == PersistedScopeKind::Included
         && &scope.openedScope() == &path.owningScope()
         && samePhysicalFile(scope.identity(), path.owningScopeIdentity())
         && scope.identity().source == path.owningScopeIdentity().source
         && scope.trashCapability() == path.trashCapability() && snapshot.handleBudget()
         && path.m_retainedHandleReservation.belongsTo(*snapshot.handleBudget())
         && path.m_retainedHandleReservation.count() == nativeHandleCount(path.openedFile());
}

PhysicalIdentityResult revalidateAuthorizedScopeLocator(
  const ScopeAuthorizationSnapshot& snapshot,
  const qsizetype scopeIndex,
  const OperationHandleBudget::Lease& retainedHeadroom,
  const std::function<void()>& peakHandleObserver)
{
  ValidatedScopeLocatorResult proof =
    openValidatedScopeLocator(snapshot, scopeIndex, retainedHeadroom, peakHandleObserver);
  if (!proof) return std::unexpected(std::move(proof.error()));
  return proof->heldIdentity;
}

PhysicalIdentityResult revalidateAuthorizedPathLocator(
  const AuthorizedPath& path,
  const ScopeAuthorizationSnapshot& snapshot,
  const OperationHandleBudget::Lease& retainedHeadroom,
  const std::function<void()>& peakHandleObserver,
  const ScopeAuthorizationTestingHooks* testingHooks)
{
  const auto staleError = [&]() {
    return FileIdentityError{
      FileIdentityErrorCode::PathChangedDuringInspection,
      FileIdentityOperation::OpenRelative,
      NativeErrorDomain::None,
      0U,
      path.relativePath(),
      std::nullopt};
  };
  if (!authorizedPathMatchesSnapshot(path, snapshot))
  {
    return std::unexpected(staleError());
  }
  const qsizetype requiredHandles = authorizedPathRevalidationHeadroomReservation(path, snapshot);
  if (!validHeadroom(snapshot, retainedHeadroom, requiredHandles))
  {
    return std::unexpected(
      handleReservationError(path.relativePath(), FileIdentityOperation::OpenRelative));
  }
  PhysicalIdentityResult scopeBound = revalidateAuthorizedScopeLocator(
    snapshot, path.scopeIndex(), retainedHeadroom, peakHandleObserver);
  if (!scopeBound)
  {
    return std::unexpected(std::move(scopeBound.error()));
  }
  if (testingHooks != nullptr && testingHooks->afterInitialScopeRevalidation)
  {
    testingHooks->afterInitialScopeRevalidation();
  }
  PhysicalIdentityResult held = path.queryOpenedFileIdentity();
  if (!held)
  {
    return std::unexpected(std::move(held.error()));
  }
  if (
    !sameContentSnapshot(path.openedIdentity(), *held)
    || held->finalNormalizedPath != path.openedIdentity().finalNormalizedPath)
  {
    return std::unexpected(staleError());
  }
  {
    FileInspectionResult rebound = inspectPhysicalChildForRead(
      path.owningScope(), path.relativePath(), {}, path.contentLeaseMode());
    if (!rebound)
    {
      return std::unexpected(std::move(rebound.error()));
    }
    if (peakHandleObserver)
    {
      peakHandleObserver();
    }
    if (nativeHandleCount(*rebound) != path.retainedHandleReservation())
    {
      return std::unexpected(staleError());
    }
    PhysicalIdentityResult reboundIdentity = queryPhysicalFileHandle(*rebound);
    if (!reboundIdentity)
    {
      return std::unexpected(std::move(reboundIdentity.error()));
    }
    if (
      !sameContentSnapshot(*held, *reboundIdentity)
      || reboundIdentity->finalNormalizedPath != path.openedIdentity().finalNormalizedPath
      || !sameAncestorIdentityChain(path.openedAncestorIdentities(), rebound->ancestorIdentities))
    {
      return std::unexpected(staleError());
    }
  }

  // The relative rebound above intentionally releases all transient child
  // handles before this final absolute root proof. This keeps read
  // revalidation at max(path, scope) headroom while making the final proof the
  // namespace linearization point.
  ValidatedScopeLocatorResult finalScopeProof =
    openValidatedScopeLocator(snapshot, path.scopeIndex(), retainedHeadroom, peakHandleObserver);
  if (!finalScopeProof)
  {
    return std::unexpected(std::move(finalScopeProof.error()));
  }
  if (
    testingHooks != nullptr && testingHooks->finalPathScopeLocatorMatches
    && !testingHooks->finalPathScopeLocatorMatches())
  {
    return std::unexpected(staleError());
  }
  if (testingHooks != nullptr && testingHooks->afterFinalPathScopeProofBeforeContentQuery)
  {
    testingHooks->afterFinalPathScopeProofBeforeContentQuery();
  }
  PhysicalIdentityResult finalHeld = path.queryOpenedFileIdentity();
  if (
    !finalHeld || !sameContentSnapshot(*held, *finalHeld)
    || finalHeld->finalNormalizedPath != path.openedIdentity().finalNormalizedPath
    || !scopeProofStillBound(snapshot.authorizedScopes().at(path.scopeIndex()), *finalScopeProof))
  {
    return std::unexpected(staleError());
  }
  return *finalHeld;
}

FileInspectionResult openAuthorizedPathForMutation(
  const AuthorizedPath& path,
  const ScopeAuthorizationSnapshot& snapshot,
  const OperationHandleBudget::Lease& retainedHeadroom,
  const std::function<void()>& peakHandleObserver,
  const ScopeAuthorizationTestingHooks* testingHooks)
{
  if (
    path.trashCapability() != TrashCapability::RecycleBin
    || !authorizedPathMatchesSnapshot(path, snapshot))
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::InvalidPath,
        FileIdentityOperation::OpenForMutation,
        NativeErrorDomain::None,
        0U,
        path.relativePath(),
        std::nullopt});
  }
  const qsizetype requiredHeadroom = authorizedPathMutationHeadroomReservation(path, snapshot);
  if (!validHeadroom(snapshot, retainedHeadroom, requiredHeadroom))
  {
    return std::unexpected(
      handleReservationError(path.relativePath(), FileIdentityOperation::OpenForMutation));
  }
  PhysicalIdentityResult locatorBound = revalidateAuthorizedPathLocator(
    path, snapshot, retainedHeadroom, peakHandleObserver, testingHooks);
  if (!locatorBound)
  {
    return std::unexpected(std::move(locatorBound.error()));
  }
  if (testingHooks != nullptr && testingHooks->afterPathRevalidationBeforeMutationOpen)
  {
    testingHooks->afterPathRevalidationBeforeMutationOpen();
  }
  FileInspectionResult mutationHandle =
    inspectPhysicalChildForMutation(path.owningScope(), path.relativePath(), *locatorBound);
  if (!mutationHandle)
  {
    return std::unexpected(std::move(mutationHandle.error()));
  }
  if (peakHandleObserver)
  {
    peakHandleObserver();
  }
  if (nativeHandleCount(*mutationHandle) != path.retainedHandleReservation())
  {
    return std::unexpected(
      handleReservationError(path.relativePath(), FileIdentityOperation::OpenForMutation));
  }
  if (!sameAncestorIdentityChain(
        path.openedAncestorIdentities(), mutationHandle->ancestorIdentities))
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::PathChangedDuringInspection,
        FileIdentityOperation::OpenForMutation,
        NativeErrorDomain::None,
        0U,
        path.relativePath(),
        std::nullopt});
  }
  // Keep the destructive handle and its complete ancestor chain live while
  // proving that the absolute scope locator still names the retained root.
  // This is the mutation namespace linearization point and therefore requires
  // path + scope headroom rather than max(path, scope).
  ValidatedScopeLocatorResult finalScopeProof =
    openValidatedScopeLocator(snapshot, path.scopeIndex(), retainedHeadroom, peakHandleObserver);
  if (!finalScopeProof)
  {
    return std::unexpected(std::move(finalScopeProof.error()));
  }
  if (
    testingHooks != nullptr && testingHooks->finalMutationScopeLocatorMatches
    && !testingHooks->finalMutationScopeLocatorMatches())
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::PathChangedDuringInspection,
        FileIdentityOperation::OpenForMutation,
        NativeErrorDomain::None,
        0U,
        path.relativePath(),
        std::nullopt});
  }
  PhysicalIdentityResult mutationIdentity = queryPhysicalFileHandle(*mutationHandle);
  if (
    !mutationIdentity || !sameContentSnapshot(*locatorBound, *mutationIdentity)
    || mutationIdentity->finalNormalizedPath != path.openedIdentity().finalNormalizedPath
    || !scopeProofStillBound(snapshot.authorizedScopes().at(path.scopeIndex()), *finalScopeProof))
  {
    return std::unexpected(
      FileIdentityError{
        FileIdentityErrorCode::PathChangedDuringInspection,
        FileIdentityOperation::OpenForMutation,
        NativeErrorDomain::None,
        0U,
        path.relativePath(),
        std::nullopt});
  }
  return mutationHandle;
}

TrashCapability trashCapabilityForLocator(const QString& locator) noexcept
{
  // Reparse-point and extended-file-ID support describe which identity proof
  // routes are available; neither is a Recycle Bin capability flag. The shell
  // can recycle from local fixed exFAT volumes, where both features may be
  // absent. Remote, removable, optical, and malformed locators remain
  // scan-only.
  return driveTrashCapabilityForLocator(locator);
}

bool sameAuthorizedScope(const AuthorizedScope& left, const AuthorizedScope& right) noexcept
{
  return samePhysicalFile(left.identity(), right.identity())
         && left.identity().source == right.identity().source
         && left.trashCapability() == right.trashCapability();
}

bool authorizedScopePhysicallyContains(
  const AuthorizedScope& parent, const AuthorizedScope& child) noexcept
{
  if (sameAuthorizedScope(parent, child))
  {
    return true;
  }
  return std::ranges::any_of(
    child.openedScope().ancestorIdentities, [&](const PhysicalFileIdentity& ancestor) {
      return samePhysicalFile(parent.identity(), ancestor)
             && parent.identity().source == ancestor.source;
    });
}

QString scopeQuarantineReasonName(const ScopeQuarantineReason reason)
{
  switch (reason)
  {
    case ScopeQuarantineReason::InvalidLocator:
      return QStringLiteral("InvalidLocator");
    case ScopeQuarantineReason::MissingPath:
      return QStringLiteral("MissingPath");
    case ScopeQuarantineReason::NotDirectory:
      return QStringLiteral("NotDirectory");
    case ScopeQuarantineReason::ReparsePoint:
      return QStringLiteral("ReparsePoint");
    case ScopeQuarantineReason::IdentityFailure:
      return QStringLiteral("IdentityFailure");
    case ScopeQuarantineReason::IntrinsicProtectedPath:
      return QStringLiteral("IntrinsicProtectedPath");
  }
  return QStringLiteral("Unknown");
}

}  // namespace dedup
