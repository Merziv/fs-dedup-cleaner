#include "ApplicationIcon.h"

#include <QtCore/QString>

namespace dedup {

QIcon applicationIcon()
{
  return QIcon(QStringLiteral(":/icons/fs_dedup_cleaner.ico"));
}

}  // namespace dedup
