#pragma once

#include "ScanTypes.h"

#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVector>

namespace dedup {

struct DuplicateFileRank
{
  int rank = 0;
  QString confidence;
  QStringList reasons;
  bool recommendedKeep = false;
};

[[nodiscard]] QVector<DuplicateFileRank> rankOldestCandidates(const QVector<DuplicateFile>& files);

[[nodiscard]] int recommendedKeepIndex(const QVector<DuplicateFileRank>& ranking);

[[nodiscard]] QString recommendedKeepPath(const QVector<DuplicateFile>& files);

[[nodiscard]] QVector<DuplicateFile> ensureRecommendedKeepVisible(
  QVector<DuplicateFile> visibleFiles,
  const QVector<DuplicateFile>& fullFiles,
  const QString& keepPath,
  int maxVisibleFiles);

}  // namespace dedup
