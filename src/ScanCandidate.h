#pragma once

// Discovery candidate model shared by the scan worker and its spools.

#include "FileIdentity.h"
#include "ScanTypes.h"
#include "WorkScheduler.h"

#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QString>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace scan_internal {

enum class CandidateSkipReason : std::uint8_t
{
  None,
  CloudPlaceholder,
  MissingOrNotRegularFile,
  Unreadable,
  ProbeFailed,
};

struct DiscoveredCandidate
{
  bool cloudBacked = false;
  qint64 durableJobId = 0;
  int checkedGenerationAtLease = 0;
  bool checkedGenerationAtLeaseKnown = false;
  bool membershipPresentAtLease = false;
  QByteArray cacheValidationRequeuePathKey;
  QString path;
  QByteArray pathKey;
  std::filesystem::path relativePath;
  QString volumeKey;
  dedup::MediaType mediaType = dedup::MediaType::Photo;
  qint64 sizeBytes = 0;
  qint64 createdMs = 0;
  qint64 modifiedMs = 0;
  qint64 accessedMs = 0;
  qint64 oldestMs = 0;
  qint64 newestMs = 0;
  int sourceScopeIndex = -1;
  CandidateSkipReason skipReason = CandidateSkipReason::None;
  dedup::PhysicalFileIdentity identity;
  bool identityValid = false;
  dedup::PhysicalFileIdentity parentIdentity;
  bool parentIdentityValid = false;
  // Present only for replay-hydrated candidates. Copies made by bounded
  // device/scope reshuffling share the same scheduler lease, which is
  // atomically converted into candidate-validation task admission.
  std::shared_ptr<dedup::WorkScheduler::DescriptorLease> replayDescriptorLease;
  // A separate reservation follows the candidate through validation and is
  // atomically converted into the eventual hash task plus native read buffer.
  std::shared_ptr<dedup::WorkScheduler::DescriptorLease> replayHashHeadroomLease;
};

inline QString nativePathToQString(const std::filesystem::path& path)
{
#ifdef Q_OS_WIN
  QString locator = QString::fromStdWString(path.native());
  if (locator.startsWith(QStringLiteral("\\\\?\\UNC\\"), Qt::CaseInsensitive))
  {
    locator = QStringLiteral("\\\\") + locator.sliced(8);
  }
  else if (locator.startsWith(QStringLiteral("\\\\?\\"), Qt::CaseInsensitive))
  {
    locator.remove(0, 4);
  }
  return QDir::fromNativeSeparators(locator);
#else
  return QString::fromStdString(path.native());
#endif
}

}  // namespace scan_internal
