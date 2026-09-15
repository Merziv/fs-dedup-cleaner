#include "AppVariantListModel.h"

#include <QtCore/QElapsedTimer>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

namespace {

QVector<QVariantMap> rows(const int count)
{
  QVector<QVariantMap> result;
  result.reserve(count);
  for (int index = 0; index < count; ++index)
  {
    result.push_back(
      {{QStringLiteral("key"), QString::number(index)}, {QStringLiteral("value"), index}});
  }
  return result;
}

}  // namespace

class AppVariantListModelTests final : public QObject
{
  Q_OBJECT

private slots:
  void stableLargePrefixUsesDiffSignals()
  {
    AppVariantListModel model({QByteArrayLiteral("key"), QByteArrayLiteral("value")});
    QVERIFY(model.setRows(rows(1000)));
    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    QSignalSpy changes(&model, &QAbstractItemModel::dataChanged);
    QSignalSpy inserts(&model, &QAbstractItemModel::rowsInserted);
    QVector<QVariantMap> next = rows(1001);
    next[500].insert(QStringLiteral("value"), 9999);
    QVERIFY(model.setRows(std::move(next)));
    QCOMPARE(resets.count(), 0);
    QCOMPARE(changes.count(), 1);
    QCOMPARE(inserts.count(), 1);
    QCOMPARE(model.count(), 1001);
    const int keyRole = model.roleNames().key(QByteArrayLiteral("key"));
    const int valueRole = model.roleNames().key(QByteArrayLiteral("value"));
    QCOMPARE(model.data(model.index(500, 0), keyRole).toString(), QStringLiteral("500"));
    QCOMPARE(model.data(model.index(500, 0), valueRole), QVariant{9999});
    QCOMPARE(model.data(model.index(499, 0), valueRole), QVariant{499});
    QCOMPARE(model.data(model.index(501, 0), valueRole), QVariant{501});
    QCOMPARE(model.data(model.index(1000, 0), keyRole).toString(), QStringLiteral("1000"));
    QCOMPARE(model.data(model.index(1000, 0), valueRole), QVariant{1000});
    QCOMPARE(changes.constFirst().at(0).value<QModelIndex>(), model.index(500, 0));
    QCOMPARE(changes.constFirst().at(1).value<QModelIndex>(), model.index(500, 0));
    QCOMPARE(inserts.constFirst().at(0).value<QModelIndex>(), QModelIndex{});
    QCOMPARE(inserts.constFirst().at(1).toInt(), 1000);
    QCOMPARE(inserts.constFirst().at(2).toInt(), 1000);
  }

  void reorderFallsBackToReset()
  {
    AppVariantListModel model({QByteArrayLiteral("key"), QByteArrayLiteral("value")});
    QVERIFY(model.setRows(rows(1000)));
    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    QVector<QVariantMap> next = rows(1000);
    std::swap(next[0], next[1]);
    QVERIFY(model.setRows(std::move(next)));
    QCOMPARE(resets.count(), 1);
    QCOMPARE(model.count(), 1000);
    const int keyRole = model.roleNames().key(QByteArrayLiteral("key"));
    const int valueRole = model.roleNames().key(QByteArrayLiteral("value"));
    QCOMPARE(model.data(model.index(0, 0), keyRole).toString(), QStringLiteral("1"));
    QCOMPARE(model.data(model.index(0, 0), valueRole), QVariant{1});
    QCOMPARE(model.data(model.index(1, 0), keyRole).toString(), QStringLiteral("0"));
    QCOMPARE(model.data(model.index(1, 0), valueRole), QVariant{0});
  }

  void smallKeyedChangeEmitsDataChangedOnly()
  {
    AppVariantListModel model({QByteArrayLiteral("key"), QByteArrayLiteral("value")});
    QVERIFY(model.setRows(rows(3)));
    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    QSignalSpy changes(&model, &QAbstractItemModel::dataChanged);
    QVector<QVariantMap> next = rows(3);
    next[1].insert(QStringLiteral("value"), 9999);
    QVERIFY(model.setRows(std::move(next)));
    QCOMPARE(resets.count(), 0);
    QCOMPARE(changes.count(), 1);
    QCOMPARE(changes.constFirst().at(0).value<QModelIndex>(), model.index(1, 0));
    QCOMPARE(changes.constFirst().at(1).value<QModelIndex>(), model.index(1, 0));
    const int valueRole = model.roleNames().key(QByteArrayLiteral("value"));
    QCOMPARE(model.data(model.index(0, 0), valueRole), QVariant{0});
    QCOMPARE(model.data(model.index(1, 0), valueRole), QVariant{9999});
    QCOMPARE(model.data(model.index(2, 0), valueRole), QVariant{2});
  }

  void smallKeyedAppendEmitsRowsInserted()
  {
    AppVariantListModel model({QByteArrayLiteral("key"), QByteArrayLiteral("value")});
    QVERIFY(model.setRows(rows(48)));
    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    QSignalSpy inserts(&model, &QAbstractItemModel::rowsInserted);
    QVERIFY(model.setRows(rows(96)));
    QCOMPARE(resets.count(), 0);
    QCOMPARE(inserts.count(), 1);
    QCOMPARE(inserts.constFirst().at(1).toInt(), 48);
    QCOMPARE(inserts.constFirst().at(2).toInt(), 95);
    QCOMPARE(model.count(), 96);
  }

  void keylessRowsFallBackToReset()
  {
    AppVariantListModel model({QByteArrayLiteral("value")});
    QVector<QVariantMap> initial;
    QVector<QVariantMap> next;
    for (int index = 0; index < 3; ++index)
    {
      initial.push_back({{QStringLiteral("value"), index}});
      next.push_back({{QStringLiteral("value"), index == 1 ? 9999 : index}});
    }
    QVERIFY(model.setRows(std::move(initial)));
    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    QSignalSpy changes(&model, &QAbstractItemModel::dataChanged);
    QVERIFY(model.setRows(std::move(next)));
    QCOMPARE(resets.count(), 1);
    QCOMPARE(changes.count(), 0);
    const int valueRole = model.roleNames().key(QByteArrayLiteral("value"));
    QCOMPARE(model.data(model.index(1, 0), valueRole), QVariant{9999});
  }

  void rowMissingKeyAfterKeyedFirstRowFallsBackToReset()
  {
    AppVariantListModel model({QByteArrayLiteral("key"), QByteArrayLiteral("value")});
    QVERIFY(model.setRows(rows(3)));
    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    QSignalSpy changes(&model, &QAbstractItemModel::dataChanged);
    QVector<QVariantMap> next = rows(3);
    next[2].remove(QStringLiteral("key"));
    QVERIFY(model.setRows(std::move(next)));
    QCOMPARE(resets.count(), 1);
    QCOMPARE(changes.count(), 0);
    QCOMPARE(model.count(), 3);
  }

  void singleChangeInFiftyThousandRowsStaysWithinUiBudget()
  {
    AppVariantListModel model({QByteArrayLiteral("key"), QByteArrayLiteral("value")});
    QVERIFY(model.setRows(rows(50000)));
    QVector<QVariantMap> next = rows(50000);
    next[25000].insert(QStringLiteral("value"), 42);
    QElapsedTimer timer;
    timer.start();
    QVERIFY(model.setRows(std::move(next)));
    const qint64 elapsedMs = timer.elapsed();
#ifdef NDEBUG
    constexpr qint64 budgetMs = 50;
#else
    constexpr qint64 budgetMs = 250;
#endif
    const QByteArray diagnostics =
      QStringLiteral("large stable model diff took %1 ms; budget is %2 ms")
        .arg(elapsedMs)
        .arg(budgetMs)
        .toUtf8();
    QVERIFY2(elapsedMs < budgetMs, diagnostics.constData());
    QCOMPARE(model.count(), 50000);
    const int keyRole = model.roleNames().key(QByteArrayLiteral("key"));
    const int valueRole = model.roleNames().key(QByteArrayLiteral("value"));
    QCOMPARE(model.data(model.index(25000, 0), keyRole).toString(), QStringLiteral("25000"));
    QCOMPARE(model.data(model.index(25000, 0), valueRole), QVariant{42});
    QCOMPARE(model.data(model.index(24999, 0), valueRole), QVariant{24999});
    QCOMPARE(model.data(model.index(25001, 0), valueRole), QVariant{25001});
  }
};

QTEST_GUILESS_MAIN(AppVariantListModelTests)

#include "AppVariantListModelTests.moc"
