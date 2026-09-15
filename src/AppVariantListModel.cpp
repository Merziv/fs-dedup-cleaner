#include "AppVariantListModel.h"

#include <QtCore/QModelIndex>
#include <algorithm>
#include <utility>

AppVariantListModel::AppVariantListModel(QVector<QByteArray> roles, QObject* parent)
  : QAbstractListModel(parent), m_roles(std::move(roles))
{
  if (!m_roles.contains(QByteArrayLiteral("modelData")))
  {
    m_roles.push_front(QByteArrayLiteral("modelData"));
  }
  int roleId = Qt::UserRole + 1;
  for (const QByteArray& roleName : std::as_const(m_roles))
  {
    if (roleName.isEmpty() || m_roleIds.contains(roleName))
    {
      continue;
    }
    m_roleNames.insert(roleId, roleName);
    m_roleIds.insert(roleName, roleId);
    ++roleId;
  }
}

int AppVariantListModel::rowCount(const QModelIndex& parent) const
{
  return parent.isValid() ? 0 : m_rows.size();
}

QVariant AppVariantListModel::data(const QModelIndex& index, const int role) const
{
  if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
  {
    return {};
  }
  const QByteArray roleName = m_roleNames.value(role);
  if (roleName.isEmpty())
  {
    return {};
  }
  const QVariantMap& row = m_rows.at(index.row());
  return roleName == QByteArrayLiteral("modelData") ? QVariant(row)
                                                    : row.value(QString::fromUtf8(roleName));
}

QHash<int, QByteArray> AppVariantListModel::roleNames() const
{
  return m_roleNames;
}

bool AppVariantListModel::isEmpty() const
{
  return m_rows.isEmpty();
}

int AppVariantListModel::count() const
{
  return m_rows.size();
}

QVariantList AppVariantListModel::toVariantList() const
{
  QVariantList variants;
  variants.reserve(m_rows.size());
  for (const QVariantMap& row : m_rows)
  {
    variants.push_back(row);
  }
  return variants;
}

QVariantMap AppVariantListModel::rowAt(const int row) const
{
  return row < 0 || row >= m_rows.size() ? QVariantMap() : m_rows.at(row);
}

int AppVariantListModel::rowForStringRole(const QByteArray& roleName, const QString& value) const
{
  const QString roleKey = QString::fromUtf8(roleName);
  for (int row = 0; row < m_rows.size(); ++row)
  {
    if (m_rows.at(row).value(roleKey).toString() == value)
    {
      return row;
    }
  }
  return -1;
}

bool AppVariantListModel::clear(const bool releaseMemory)
{
  if (m_rows.isEmpty())
  {
    return false;
  }
  beginResetModel();
  if (releaseMemory)
  {
    QVector<QVariantMap> empty;
    m_rows.swap(empty);
  }
  else
  {
    m_rows.clear();
  }
  endResetModel();
  return true;
}

bool AppVariantListModel::setRows(QVector<QVariantMap>&& rows)
{
  if (m_rows == rows)
  {
    return false;
  }
  QString identityRole;
  if (
    (!rows.isEmpty() && rows.constFirst().contains(QStringLiteral("key")))
    || (!m_rows.isEmpty() && m_rows.constFirst().contains(QStringLiteral("key"))))
  {
    identityRole = QStringLiteral("key");
  }
  else if (
    (!rows.isEmpty() && rows.constFirst().contains(QStringLiteral("path")))
    || (!m_rows.isEmpty() && m_rows.constFirst().contains(QStringLiteral("path"))))
  {
    identityRole = QStringLiteral("path");
  }
  if (!identityRole.isEmpty())
  {
    const int commonCount = qMin(m_rows.size(), rows.size());
    bool commonIdentityPrefix = true;
    QVector<QPair<int, int>> changedRanges;
    int changedRangeStart = -1;
    for (int index = 0; index < commonCount; ++index)
    {
      const auto oldIdentity = m_rows.at(index).constFind(identityRole);
      const auto newIdentity = rows.at(index).constFind(identityRole);
      if (
        oldIdentity == m_rows.at(index).cend() || newIdentity == rows.at(index).cend()
        || oldIdentity.value() != newIdentity.value())
      {
        commonIdentityPrefix = false;
        break;
      }
      if (m_rows.at(index) != rows.at(index))
      {
        if (changedRangeStart < 0)
        {
          changedRangeStart = index;
        }
      }
      else if (changedRangeStart >= 0)
      {
        changedRanges.push_back({changedRangeStart, index});
        changedRangeStart = -1;
      }
    }
    if (commonIdentityPrefix)
    {
      if (changedRangeStart >= 0)
      {
        changedRanges.push_back({changedRangeStart, commonCount});
      }
      for (const QPair<int, int>& range : std::as_const(changedRanges))
      {
        for (int index = range.first; index < range.second; ++index)
        {
          m_rows[index] = std::move(rows[index]);
        }
        Q_EMIT dataChanged(index(range.first, 0), index(range.second - 1, 0), m_roleNames.keys());
      }
      if (rows.size() > m_rows.size())
      {
        const int first = m_rows.size();
        const int last = rows.size() - 1;
        beginInsertRows(QModelIndex(), first, last);
        m_rows.reserve(rows.size());
        for (int index = first; index <= last; ++index)
        {
          m_rows.push_back(std::move(rows[index]));
        }
        endInsertRows();
      }
      else if (rows.size() < m_rows.size())
      {
        const int first = rows.size();
        const int last = m_rows.size() - 1;
        beginRemoveRows(QModelIndex(), first, last);
        m_rows.resize(rows.size());
        endRemoveRows();
      }
      return true;
    }
  }
  beginResetModel();
  m_rows = std::move(rows);
  endResetModel();
  return true;
}

bool AppVariantListModel::replaceRow(const int row, QVariantMap nextRow)
{
  if (row < 0 || row >= m_rows.size() || m_rows.at(row) == nextRow)
  {
    return false;
  }
  m_rows[row] = std::move(nextRow);
  const QModelIndex changed = index(row, 0);
  Q_EMIT dataChanged(changed, changed, m_roleNames.keys());
  return true;
}
