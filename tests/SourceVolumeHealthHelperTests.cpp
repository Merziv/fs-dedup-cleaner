#include "SourceVolumeHealthHelperClient.h"
#include "SourceVolumeHealth.h"
#include "SourceVolumeHealthHelperProtocol.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtTest/QTest>

#include <atomic>
#include <chrono>
#include <thread>

namespace {

dedup::SourceVolumeHealthHelperRequest sampleRequest()
{
  dedup::SourceVolumeHealthHelperRequest request;
  request.locators = {QStringLiteral("C:/"), QStringLiteral("D:/")};
  request.timeoutMs = 1250;
  return request;
}

}  // namespace

class SourceVolumeHealthHelperTests final : public QObject
{
  Q_OBJECT

private slots:
  void normalizedRootResolvesUncSharesWithoutProbingStorage()
  {
#ifdef Q_OS_WIN
    // An unreachable host must not reach QStorageInfo (redirector timeout).
    QCOMPARE(
      dedup::SourceVolumeHealthProbe::normalizedRoot(QStringLiteral("\\\\no-such-nas\\Photos\\2024")),
      QStringLiteral("//no-such-nas/photos/"));
    QCOMPARE(
      dedup::SourceVolumeHealthProbe::normalizedRoot(QStringLiteral("//?/UNC/No-Such-NAS/Photos/x")),
      QStringLiteral("//no-such-nas/photos/"));
    QCOMPARE(
      dedup::SourceVolumeHealthProbe::normalizedRoot(QStringLiteral("c:\\Users")), QStringLiteral("C:/"));
#else
    QSKIP("UNC roots are Windows-only.");
#endif
  }

  void requestRoundTripPreservesBoundedDeadline()
  {
    const auto encoded = dedup::encodeSourceVolumeHealthHelperRequest(sampleRequest());
    QVERIFY2(encoded.has_value(), encoded ? "" : qPrintable(encoded.error()));
    const auto decoded = dedup::decodeSourceVolumeHealthHelperRequest(*encoded);
    QVERIFY2(decoded.has_value(), decoded ? "" : qPrintable(decoded.error()));
    QCOMPARE(decoded->locators, QStringList({QStringLiteral("C:/"), QStringLiteral("D:/")}));
    QCOMPARE(decoded->timeoutMs, qint64{1250});
  }

  void responseRoundTripPreservesHealthAndErrors()
  {
    dedup::SourceVolumeHealthHelperResponse response;
    response.success = false;
    response.timedOut = true;
    response.errorMessage = QStringLiteral("Windows volume health query timed out.");
    dedup::SourceVolumeHealth health;
    health.rootPath = QStringLiteral("C:/");
    health.state = dedup::SourceVolumeHealthState::Warning;
    health.operationalStatus = {QStringLiteral("3")};
    health.warningMessage = QStringLiteral("warning");
    response.probe.volumesByRoot.insert(health.rootPath, health);

    const auto encoded = dedup::encodeSourceVolumeHealthHelperResponse(response);
    QVERIFY2(encoded.has_value(), encoded ? "" : qPrintable(encoded.error()));
    const auto decoded = dedup::decodeSourceVolumeHealthHelperResponse(*encoded);
    QVERIFY2(decoded.has_value(), decoded ? "" : qPrintable(decoded.error()));
    QVERIFY(!decoded->success);
    QVERIFY(decoded->timedOut);
    QCOMPARE(decoded->errorMessage, response.errorMessage);
    QCOMPARE(decoded->probe.volumesByRoot.value(QStringLiteral("C:/")).state,
             dedup::SourceVolumeHealthState::Warning);
  }

  void cancellationBeforeLaunchIsSettledWithoutAChild()
  {
    dedup::SourceVolumeHealthHelperClient::Options options;
    options.helperPath = QDir(QCoreApplication::applicationDirPath())
                           .filePath(QStringLiteral("does-not-exist.exe"));
    dedup::SourceVolumeHealthHelperClient client(options);
    std::atomic_bool cancellation = true;
    const auto result = client.run({QStringLiteral("C:/")}, &cancellation);
    QVERIFY(result.cancelled);
    QVERIFY(!result.success);
    QVERIFY(!result.errorMessage.isEmpty());
  }

  void cancellationReapsUncooperativeHealthHelperWithinBound()
  {
    const QString helperPath = QDir(QCoreApplication::applicationDirPath())
                                 .filePath(QStringLiteral("fs_dedup_database_relocation_helper_hang.exe"));
    if (!QFileInfo::exists(helperPath))
      QSKIP("The deliberately uncooperative helper fixture is not deployed.");

    dedup::SourceVolumeHealthHelperClient::Options options;
    options.helperPath = helperPath;
    options.cancellationGraceMs = 50;
    dedup::SourceVolumeHealthHelperClient client(options);
    std::atomic_bool cancellation = false;
    std::thread cancelThread([&cancellation]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      cancellation.store(true, std::memory_order_release);
    });
    QElapsedTimer timer;
    timer.start();
    const auto result = client.run({QStringLiteral("C:/")}, &cancellation);
    cancelThread.join();
    QVERIFY(result.cancelled);
    QVERIFY(!result.success);
    QVERIFY(result.helperProcessId > 0);
    QVERIFY2(timer.elapsed() < 2000, qPrintable(QString::number(timer.elapsed())));
  }
};

QTEST_MAIN(SourceVolumeHealthHelperTests)
#include "SourceVolumeHealthHelperTests.moc"
