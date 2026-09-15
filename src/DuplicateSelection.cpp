#include "DuplicateSelection.h"

#include "PathUtils.h"

#include <algorithm>
#include <limits>

namespace {

qint64 sortableTimestamp(qint64 value)
{
  if (value <= 0)
  {
    return std::numeric_limits<qint64>::max();
  }
  return value;
}

}  // namespace

namespace dedup {

QVector<DuplicateFileRank> rankOldestCandidates(const QVector<DuplicateFile>& files)
{
  QVector<DuplicateFileRank> ranked(files.size());
  if (files.isEmpty())
  {
    return ranked;
  }

  QVector<int> order;
  order.reserve(files.size());
  for (int index = 0; index < files.size(); ++index)
  {
    order.push_back(index);
  }

  std::sort(order.begin(), order.end(), [&](int lhsIndex, int rhsIndex) {
    const DuplicateFile& lhs = files.at(lhsIndex);
    const DuplicateFile& rhs = files.at(rhsIndex);

    const qint64 lhsOldest = sortableTimestamp(lhs.oldestMs);
    const qint64 rhsOldest = sortableTimestamp(rhs.oldestMs);
    if (lhsOldest != rhsOldest)
    {
      return lhsOldest < rhsOldest;
    }

    const qint64 lhsCreated = sortableTimestamp(lhs.createdMs);
    const qint64 rhsCreated = sortableTimestamp(rhs.createdMs);
    if (lhsCreated != rhsCreated)
    {
      return lhsCreated < rhsCreated;
    }

    const qint64 lhsModified = sortableTimestamp(lhs.modifiedMs);
    const qint64 rhsModified = sortableTimestamp(rhs.modifiedMs);
    if (lhsModified != rhsModified)
    {
      return lhsModified < rhsModified;
    }

    const qint64 lhsAccessed = sortableTimestamp(lhs.accessedMs);
    const qint64 rhsAccessed = sortableTimestamp(rhs.accessedMs);
    if (lhsAccessed != rhsAccessed)
    {
      return lhsAccessed < rhsAccessed;
    }

    return lhs.path.compare(rhs.path, Qt::CaseInsensitive) < 0;
  });

  qint64 bestOldest = std::numeric_limits<qint64>::max();
  qint64 bestCreated = std::numeric_limits<qint64>::max();
  int bestOldestCount = 0;
  int bestCreatedCount = 0;

  for (const DuplicateFile& file : files)
  {
    if (file.oldestMs > 0)
    {
      if (file.oldestMs < bestOldest)
      {
        bestOldest = file.oldestMs;
        bestOldestCount = 1;
      }
      else if (file.oldestMs == bestOldest)
      {
        bestOldestCount += 1;
      }
    }

    if (file.createdMs > 0)
    {
      if (file.createdMs < bestCreated)
      {
        bestCreated = file.createdMs;
        bestCreatedCount = 1;
      }
      else if (file.createdMs == bestCreated)
      {
        bestCreatedCount += 1;
      }
    }
  }

  for (int position = 0; position < order.size(); ++position)
  {
    const int sourceIndex = order.at(position);
    const DuplicateFile& file = files.at(sourceIndex);

    DuplicateFileRank meta;
    meta.rank = position + 1;
    meta.recommendedKeep = (position == 0);

    const int timestampCoverage =
      (file.createdMs > 0 ? 1 : 0) + (file.modifiedMs > 0 ? 1 : 0) + (file.accessedMs > 0 ? 1 : 0);

    if (file.oldestMs <= 0)
    {
      meta.confidence = QStringLiteral("Low");
      meta.reasons.push_back(QStringLiteral(
        "No valid oldest-touch timestamp found "
        "(created/modified/accessed are missing)."));
    }
    else if (file.oldestMs == bestOldest && bestOldestCount == 1 && file.createdMs > 0)
    {
      meta.confidence = QStringLiteral("High");
      meta.reasons.push_back(
        QStringLiteral("Unique earliest oldest-touch timestamp in this duplicate group."));
    }
    else if (file.oldestMs == bestOldest)
    {
      meta.confidence = QStringLiteral("Medium");
      meta.reasons.push_back(
        QStringLiteral("Shares earliest oldest-touch timestamp with %1 file(s).")
          .arg(bestOldestCount));
    }
    else
    {
      meta.confidence = timestampCoverage >= 2 ? QStringLiteral("Medium") : QStringLiteral("Low");
      meta.reasons.push_back(
        QStringLiteral("Oldest-touch timestamp is newer than the best-ranked candidate."));
    }

    if (file.createdMs > 0 && bestCreated != std::numeric_limits<qint64>::max())
    {
      if (file.createdMs == bestCreated && bestCreatedCount == 1)
      {
        meta.reasons.push_back(QStringLiteral("Unique earliest created timestamp."));
      }
      else if (file.createdMs == bestCreated)
      {
        meta.reasons.push_back(QStringLiteral("Shares earliest created timestamp with %1 file(s).")
                                 .arg(bestCreatedCount));
      }
      else
      {
        meta.reasons.push_back(QStringLiteral(
          "Created timestamp exists but is newer than the "
          "earliest created evidence."));
      }
    }
    else
    {
      meta.reasons.push_back(QStringLiteral(
        "Created timestamp unavailable; relying on "
        "modified/accessed timestamps."));
    }

    meta.reasons.push_back(
      QStringLiteral("Timestamp coverage: %1/3 fields available.").arg(timestampCoverage));
    ranked.replace(sourceIndex, meta);
  }

  return ranked;
}

int recommendedKeepIndex(const QVector<DuplicateFileRank>& ranking)
{
  for (int index = 0; index < ranking.size(); ++index)
  {
    if (ranking.at(index).recommendedKeep)
    {
      return index;
    }
  }
  return -1;
}

QString recommendedKeepPath(const QVector<DuplicateFile>& files)
{
  if (files.isEmpty())
  {
    return {};
  }

  const QVector<DuplicateFileRank> ranking = rankOldestCandidates(files);
  const int keepIndex = recommendedKeepIndex(ranking);
  if (keepIndex < 0 || keepIndex >= files.size())
  {
    return {};
  }

  return files.at(keepIndex).path;
}

QVector<DuplicateFile> ensureRecommendedKeepVisible(
  QVector<DuplicateFile> visibleFiles,
  const QVector<DuplicateFile>& fullFiles,
  const QString& keepPath,
  int maxVisibleFiles)
{
  if (keepPath.isEmpty() || maxVisibleFiles <= 0)
  {
    return visibleFiles;
  }

  if (visibleFiles.size() > maxVisibleFiles)
  {
    visibleFiles.resize(maxVisibleFiles);
  }

  const QString keepKey = normalizePathForCompare(keepPath);
  if (keepKey.isEmpty())
  {
    return visibleFiles;
  }

  for (const DuplicateFile& file : visibleFiles)
  {
    if (normalizePathForCompare(file.path) == keepKey)
    {
      return visibleFiles;
    }
  }

  for (const DuplicateFile& file : fullFiles)
  {
    if (normalizePathForCompare(file.path) != keepKey)
    {
      continue;
    }

    if (visibleFiles.size() >= maxVisibleFiles && !visibleFiles.isEmpty())
    {
      visibleFiles.replace(visibleFiles.size() - 1, file);
    }
    else
    {
      visibleFiles.push_back(file);
    }
    return visibleFiles;
  }

  return visibleFiles;
}

}  // namespace dedup
