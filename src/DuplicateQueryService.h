#pragma once

#include "AppDataPaths.h"
#include "OperationContext.h"
#include "OperationError.h"
#include "ScanTypes.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QRandomGenerator>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <QtCore/QStandardPaths>
#include <QtCore/QStorageInfo>
#include <QtCore/QUuid>
#include <QtCore/QStringList>
#include <QtCore/QHash>
#include <QtCore/QVector>
#include <algorithm>
#include <functional>
#include <optional>

class DuplicateQueryService final
{
public:
  struct FilesRequest final
  {
    QString databasePath;
    dedup::DuplicateGroup group;
    QStringList scopes;
    QStringList excludedScopes;
    int maxFiles = -1;
    dedup::OperationContext context;
  };

  struct FilesResult final
  {
    QVector<dedup::DuplicateFile> files;
    std::optional<dedup::OperationError> error;
    bool cancelled = false;
  };

  struct OverviewMetrics final
  {
    qint64 totalGroupCount = 0;
    qint64 totalReclaimableBytes = 0;
    qint64 photoGroupCount = 0;
    qint64 photoReclaimableBytes = 0;
    qint64 videoGroupCount = 0;
    qint64 videoReclaimableBytes = 0;
    qint64 highCopyGroupCount = 0;
    qint64 highCopyReclaimableBytes = 0;
    bool valid = false;

    bool operator==(const OverviewMetrics&) const = default;
  };

  struct GroupsRequest final
  {
    QString databasePath;
    dedup::MediaMode mediaMode = dedup::MediaMode::Both;
    QStringList scopes;
    QStringList excludedScopes;
    int maxGroups = -1;
    int offsetGroups = 0;
    int groupSort = 0;
    // A visible page can be refreshed during an active scan without forcing
    // SQLite to materialize COUNT(*) OVER() across the whole duplicate set.
    // The controller retains the last authoritative total until an idle load.
    bool includeTotalGroupCount = true;
    dedup::OperationContext context;
    QString groupsSummaryPath;
    quint64 groupsSummaryRevision = 0;
    quint64 committedResultsGeneration = 0;
    // When non-zero, the summary may be valid for this older revision; only
    // the listed group signatures changed since then and are recomputed.
    quint64 groupsSummaryPatchBaseRevision = 0;
    QStringList groupsSummaryPatchGroupKeys;
    int minimumCopies = 2;
    QString searchQuery;
    std::function<void()> beforeSummaryReadForTesting;
  };

  struct GroupsResult final
  {
    QVector<dedup::DuplicateGroup> groups;
    qint64 totalGroupCount = 0;
    qint64 matchingGroupCount = 0;
    bool totalGroupCountKnown = true;
    OverviewMetrics overviewMetrics;
    QString groupsSummaryPath;
    bool groupsSummaryCacheHit = false;
    // ASCII "name=ms" pairs separated by spaces, at most 512 characters.
    QString groupsLoadPhaseTimings;
    std::optional<dedup::OperationError> error;
    bool cancelled = false;
  };

  struct LocationSummary final
  {
    QByteArray locationKey;
    QString displayPath;
    qint64 totalCount = 0;
    qint64 markedCount = 0;
  };

  struct LocationIndexRequest final
  {
    QString databasePath;
    dedup::DuplicateGroup group;
    QStringList scopes;
    QStringList excludedScopes;
    QStringList markedPaths;
    dedup::OperationContext context;
  };

  struct LocationIndexResult final
  {
    QString groupKey;
    QString manifestPath;
    QVector<LocationSummary> locations;
    qint64 totalFileCount = 0;
    QString recommendedKeepPath;
    std::optional<dedup::OperationError> error;
    bool cancelled = false;
  };

  struct LocationPageCursor final
  {
    qint64 primaryNumber = 0;
    QString foldedName;
    QByteArray pathKey;
    bool valid = false;
  };

  struct LocationPageFile final
  {
    dedup::DuplicateFile file;
    int oldestRank = 0;
    QString oldestConfidence;
    QStringList oldestReasons;
    bool recommendedKeep = false;
    bool isOldestOccurrence = false;
    bool isNewestOccurrence = false;
  };

  struct LocationPageRequest final
  {
    QString manifestPath;
    QByteArray locationKey;
    int fileSort = 0;
    int pageSize = 48;
    LocationPageCursor after;
    dedup::OperationContext context;
  };

  struct LocationPageResult final
  {
    QVector<LocationPageFile> files;
    LocationPageCursor next;
    bool hasMore = false;
    std::optional<dedup::OperationError> error;
    bool cancelled = false;
  };

  DuplicateQueryService() = delete;

  [[nodiscard]] static FilesResult loadFiles(const FilesRequest& request);
  [[nodiscard]] static GroupsResult loadGroups(const GroupsRequest& request);
  [[nodiscard]] static LocationIndexResult buildLocationIndex(const LocationIndexRequest& request);
  [[nodiscard]] static LocationPageResult loadLocationPage(const LocationPageRequest& request);
  // Persisted summaries live in groupsSummaryDirectory() as
  // "<cacheTag>-<viewTag>-<nonce>.sqlite" (16 lowercase hex digits each). The
  // tags are lookup hints; the helper checks each file's stored keys.
  // Creates the directory; empty when it cannot.
  [[nodiscard]] static QString groupsSummaryDirectory();
  // An empty tag is replaced by random digits. Empty without a directory.
  [[nodiscard]] static QString newGroupsSummaryPath(const QString& cacheTag = {}, const QString& viewTag = {});
  // Random when the identity or the lineage is unavailable, so nothing persisted matches.
  [[nodiscard]] static QString groupsSummaryCacheTag(const QString& databasePath, const QByteArray& lineage);
  [[nodiscard]] static QString groupsSummaryViewTag(
    dedup::MediaMode mode, const QStringList& scopes, const QStringList& excludedScopes);
  // The newest existing file for the view that is not retired, else a fresh path.
  [[nodiscard]] static QString groupsSummaryPathForView(
    const QString& cacheTag, const QString& viewTag, const QSet<QString>& retired);
  // Deletes every summary of another cache and keeps, for this cache, the
  // paths in keep plus the newest others up to keepCount files; an extra file
  // stays only while free space covers twice the largest kept one.
  static void pruneGroupsSummaries(const QString& cacheTag, const QSet<QString>& keep, int keepCount);
  // Structural: the helper has no application name to locate the directory.
  [[nodiscard]] static bool validGroupsSummaryPath(const QString& path);
  // Returns false when a file could not be removed; the path must not be reused.
  static bool removeGroupsSummary(const QString& path);
  static void cleanupStaleGroupsSummaries();
  static void removeLocationManifest(const QString& manifestPath);
  static void cleanupStaleLocationManifests();
};

inline QString DuplicateQueryService::groupsSummaryDirectory()
{
  QString base = dedup::appDataLocation(QStandardPaths::AppLocalDataLocation);
  if (base.isEmpty())
    base = QDir(QDir::tempPath()).filePath(QStringLiteral("fs-dedup-cleaner"));
  const QString directory = QDir::cleanPath(QDir(base).filePath(QStringLiteral("group-summaries")));
  return QDir().mkpath(directory) ? directory : QString();
}

inline QString DuplicateQueryService::newGroupsSummaryPath(const QString& cacheTag, const QString& viewTag)
{
  const auto tag = [](const QString& value) {
    return !value.isEmpty() ? value
                            : QStringLiteral("%1").arg(QRandomGenerator::system()->generate64(), 16, 16,
                                                       QLatin1Char('0'));
  };
  const QString directory = groupsSummaryDirectory();
  return directory.isEmpty() ? QString()
                             : QDir(directory).filePath(tag(cacheTag) + QLatin1Char('-') + tag(viewTag)
                                                        + QLatin1Char('-') + tag({}) + QStringLiteral(".sqlite"));
}

inline QString DuplicateQueryService::groupsSummaryPathForView(
  const QString& cacheTag, const QString& viewTag, const QSet<QString>& retired)
{
  const QString directory = groupsSummaryDirectory();
  if (directory.isEmpty())
    return {};
  for (const QFileInfo& info : QDir(directory).entryInfoList(
         {cacheTag + QLatin1Char('-') + viewTag + QStringLiteral("-*.sqlite")}, QDir::Files | QDir::NoSymLinks,
         QDir::Time))
  {
    if (!retired.contains(info.absoluteFilePath()) && validGroupsSummaryPath(info.absoluteFilePath()))
      return info.absoluteFilePath();
  }
  return newGroupsSummaryPath(cacheTag, viewTag);
}

inline void DuplicateQueryService::pruneGroupsSummaries(
  const QString& cacheTag, const QSet<QString>& keep, const int keepCount)
{
  const QString directory = groupsSummaryDirectory();
  if (directory.isEmpty())
    return;
  const QDir dir(directory);
  int kept = 0;
  qint64 largestKept = 0;
  QFileInfoList others;
  for (const QFileInfo& info :
       dir.entryInfoList({QStringLiteral("*.sqlite")}, QDir::Files | QDir::NoSymLinks, QDir::Time))
  {
    const QString path = info.absoluteFilePath();
    if (!validGroupsSummaryPath(path))
      continue;
    if (!info.fileName().startsWith(cacheTag + QLatin1Char('-')))
      removeGroupsSummary(path);
    else if (keep.contains(path))
    {
      ++kept;
      largestKept = qMax(largestKept, info.size());
    }
    else
      others.append(info);
  }
  const qint64 available = QStorageInfo(directory).bytesAvailable();
  for (const QFileInfo& info : std::as_const(others))
  {
    if (kept < keepCount && available >= 2 * largestKept)
      ++kept;
    else
      removeGroupsSummary(info.absoluteFilePath());
  }
  // A sidecar may still restore its database; it is an orphan only once that is gone.
  for (const QFileInfo& info : dir.entryInfoList(
         {QStringLiteral("*.sqlite-journal"), QStringLiteral("*.sqlite-wal"), QStringLiteral("*.sqlite-shm")},
         QDir::Files | QDir::NoSymLinks))
  {
    const QString path = info.absoluteFilePath();
    const QString database = path.left(path.lastIndexOf(QLatin1Char('-')));
    if (validGroupsSummaryPath(database) && !QFileInfo::exists(database))
      static_cast<void>(QFile::remove(path));
  }
}

inline bool DuplicateQueryService::validGroupsSummaryPath(const QString& path)
{
  static const QRegularExpression name(QRegularExpression::anchoredPattern(
    QStringLiteral("[0-9a-f]{16}-[0-9a-f]{16}-[0-9a-f]{16}\\.sqlite")));
  const QFileInfo info(path);
  const QFileInfo parent(info.absolutePath());
  return info.isAbsolute() && !info.isSymLink() && !info.isDir()
         && parent.fileName() == QLatin1String("group-summaries") && !parent.isSymLink()
         && !parent.isJunction() && name.match(info.fileName()).hasMatch();
}

inline bool DuplicateQueryService::removeGroupsSummary(const QString& path)
{
  if (!validGroupsSummaryPath(path))
    return false;
  const QFileInfo database(path);
  // A rollback journal may be needed to restore the database; delete it only
  // after the database itself is gone.
  if (database.isSymLink() || (database.exists() && !QFile::remove(database.absoluteFilePath())))
    return false;
  bool removed = true;
  for (const QString& suffix : {QStringLiteral("-journal"), QStringLiteral("-wal"),
                                QStringLiteral("-shm")})
  {
    const QFileInfo info(path + suffix);
    if (info.isSymLink() || (info.exists() && !QFile::remove(info.absoluteFilePath())))
      removed = false;
  }
  return removed;
}
