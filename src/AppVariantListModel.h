#pragma once

#include <QtCore/QAbstractListModel>
#include <QtCore/QByteArray>
#include <QtCore/QHash>
#include <QtCore/QVariantMap>
#include <QtCore/QVector>

class AppVariantListModel final : public QAbstractListModel
{
public:
  explicit AppVariantListModel(QVector<QByteArray> roles, QObject* parent = nullptr);

  [[nodiscard]] int rowCount(const QModelIndex& parent = QModelIndex()) const override;
  [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
  [[nodiscard]] QHash<int, QByteArray> roleNames() const override;
  [[nodiscard]] bool isEmpty() const;
  [[nodiscard]] int count() const;
  [[nodiscard]] QVariantList toVariantList() const;
  [[nodiscard]] QVariantMap rowAt(int row) const;
  [[nodiscard]] int rowForStringRole(const QByteArray& roleName, const QString& value) const;
  bool clear(bool releaseMemory);
  bool setRows(QVector<QVariantMap>&& rows);
  bool replaceRow(int row, QVariantMap nextRow);

private:
  QVector<QByteArray> m_roles;
  QHash<int, QByteArray> m_roleNames;
  QHash<QByteArray, int> m_roleIds;
  QVector<QVariantMap> m_rows;
};
