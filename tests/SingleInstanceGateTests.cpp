#include "SingleInstanceGate.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QCoreApplication>
#include <QtCore/QDebug>
#include <QtCore/QProcess>
#include <QtCore/QScopeGuard>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTextStream>
#include <QtCore/QUuid>
#include <QtTest/QTest>
#include <atomic>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#endif

class SingleInstanceGateTests final : public QObject
{
  Q_OBJECT

private slots:
  void activationProtocolIsExactAndVersioned();
  void secondaryActivatesPrimary();
  void separateProcessSecondaryActivatesPrimary();
  void competingSecondariesActivateOnePrimary();
  void dataDirectoryHasOneOwnerAcrossNamespaces();
};

void SingleInstanceGateTests::dataDirectoryHasOneOwnerAcrossNamespaces()
{
#ifndef Q_OS_WIN
  QSKIP("The native instance gate is Windows-only.");
#else
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString dataDirectory = directory.filePath(QStringLiteral("data"));
  const auto uniqueNamespace = []() {
    return QStringLiteral("single-instance-data-%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  };

  // Two namespaces stand in for two integrity levels, which one test process can't have.
  auto first = std::make_unique<SingleInstanceGate>();
  QCOMPARE(first->initialize(uniqueNamespace()), SingleInstanceGate::Role::Primary);
  QVERIFY(first->claimDataDirectory(dataDirectory));

  SingleInstanceGate second;
  QCOMPARE(second.initialize(uniqueNamespace()), SingleInstanceGate::Role::Primary);
  QVERIFY(!second.claimDataDirectory(dataDirectory));
  QVERIFY(second.claimDataDirectory(directory.filePath(QStringLiteral("other"))));

  first.reset();
  QVERIFY(second.claimDataDirectory(dataDirectory));
#endif
}

void SingleInstanceGateTests::activationProtocolIsExactAndVersioned()
{
  const QByteArray valid = SingleInstanceGate::activationMessage();
  QCOMPARE(valid.size(), 16);
  QVERIFY(SingleInstanceGate::isValidActivationMessage(valid));

  QByteArray wrongMagic = valid;
  wrongMagic[0] ^= 0x01;
  QVERIFY(!SingleInstanceGate::isValidActivationMessage(wrongMagic));

  QByteArray wrongVersion = valid;
  wrongVersion[8] = 2;
  QVERIFY(!SingleInstanceGate::isValidActivationMessage(wrongVersion));

  QByteArray wrongCommand = valid;
  wrongCommand[12] = 2;
  QVERIFY(!SingleInstanceGate::isValidActivationMessage(wrongCommand));

  QVERIFY(!SingleInstanceGate::isValidActivationMessage(valid.first(valid.size() - 1)));
  QVERIFY(!SingleInstanceGate::isValidActivationMessage(valid + '\0'));
}

void SingleInstanceGateTests::secondaryActivatesPrimary()
{
#ifndef Q_OS_WIN
  QSKIP("The native named-pipe instance gate is Windows-only.");
#else
  const QString instanceNamespace =
    QStringLiteral("single-instance-test-%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  SingleInstanceGate primary;
  QString primaryError;
  QCOMPARE(primary.initialize(instanceNamespace, &primaryError), SingleInstanceGate::Role::Primary);
  QVERIFY2(primaryError.isEmpty(), qPrintable(primaryError));

  int activations = 0;
  primary.setActivationHandler([&activations]() { ++activations; });

  SingleInstanceGate secondary;
  QString secondaryError;
  const SingleInstanceGate::Role secondaryRole =
    secondary.initialize(instanceNamespace, &secondaryError);
  QVERIFY2(secondaryRole != SingleInstanceGate::Role::Error, qPrintable(secondaryError));
  QCOMPARE(secondaryRole, SingleInstanceGate::Role::SecondaryActivated);
  QVERIFY2(secondaryError.isEmpty(), qPrintable(secondaryError));
  QTRY_COMPARE_WITH_TIMEOUT(activations, 1, 5'000);
#endif
}

void SingleInstanceGateTests::competingSecondariesActivateOnePrimary()
{
#ifndef Q_OS_WIN
  QSKIP("The native named-pipe instance gate is Windows-only.");
#else
  constexpr int kCompetitorCount = 100;
  const QString instanceNamespace =
    QStringLiteral("single-instance-race-%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  SingleInstanceGate primary;
  QString primaryError;
  QCOMPARE(primary.initialize(instanceNamespace, &primaryError), SingleInstanceGate::Role::Primary);
  QVERIFY2(primaryError.isEmpty(), qPrintable(primaryError));

  std::atomic_int activations = 0;
  primary.setActivationHandler(
    [&activations]() { activations.fetch_add(1, std::memory_order_relaxed); });

  std::vector<SingleInstanceGate::Role> roles(kCompetitorCount, SingleInstanceGate::Role::Error);
  std::vector<QString> errors(kCompetitorCount);
  std::vector<std::jthread> competitors;
  competitors.reserve(kCompetitorCount);
  for (int index = 0; index < kCompetitorCount; ++index)
  {
    competitors.emplace_back([&, index]() {
      SingleInstanceGate secondary;
      roles[static_cast<std::size_t>(index)] =
        secondary.initialize(instanceNamespace, &errors[static_cast<std::size_t>(index)]);
    });
  }
  competitors.clear();

  for (int index = 0; index < kCompetitorCount; ++index)
  {
    QVERIFY2(
      roles[static_cast<std::size_t>(index)] != SingleInstanceGate::Role::Error,
      qPrintable(errors[static_cast<std::size_t>(index)]));
    QCOMPARE(roles[static_cast<std::size_t>(index)], SingleInstanceGate::Role::SecondaryActivated);
    QVERIFY2(
      errors[static_cast<std::size_t>(index)].isEmpty(),
      qPrintable(errors[static_cast<std::size_t>(index)]));
  }
  QTRY_COMPARE_WITH_TIMEOUT(activations.load(std::memory_order_relaxed), kCompetitorCount, 10'000);
#endif
}

void SingleInstanceGateTests::separateProcessSecondaryActivatesPrimary()
{
#ifndef Q_OS_WIN
  QSKIP("The native named-pipe instance gate is Windows-only.");
#else
  const QString instanceNamespace =
    QStringLiteral("single-instance-process-%1").arg(QUuid::createUuid().toString(QUuid::Id128));
  SingleInstanceGate primary;
  QString primaryError;
  QCOMPARE(primary.initialize(instanceNamespace, &primaryError), SingleInstanceGate::Role::Primary);
  QVERIFY2(primaryError.isEmpty(), qPrintable(primaryError));

  int activations = 0;
  primary.setActivationHandler([&activations]() { ++activations; });

  QProcess secondary;
  secondary.setProgram(QCoreApplication::applicationFilePath());
  secondary.setArguments({QStringLiteral("--gate-helper-secondary"), instanceNamespace});
  secondary.start();
  QVERIFY2(secondary.waitForStarted(5'000), qPrintable(secondary.errorString()));
  QVERIFY2(secondary.waitForFinished(10'000), qPrintable(secondary.errorString()));
  QCOMPARE(secondary.exitStatus(), QProcess::NormalExit);
  QCOMPARE(secondary.exitCode(), 0);
  QTRY_COMPARE_WITH_TIMEOUT(activations, 1, 5'000);
#endif
}

int main(int argc, char** argv)
{
  QCoreApplication application(argc, argv);
  const QStringList arguments = application.arguments();
  if (arguments.size() == 3 && arguments.at(1) == QStringLiteral("--gate-helper-secondary"))
  {
    SingleInstanceGate secondary;
    QString errorMessage;
    const SingleInstanceGate::Role role = secondary.initialize(arguments.at(2), &errorMessage);
    if (role == SingleInstanceGate::Role::SecondaryActivated)
    {
      return 0;
    }
    qWarning().noquote() << errorMessage;
    return 2;
  }
  SingleInstanceGateTests tests;
  return QTest::qExec(&tests, argc, argv);
}

#include "SingleInstanceGateTests.moc"
