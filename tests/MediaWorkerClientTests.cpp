#include "MediaTestFixture.h"
#include "MediaWorkerClient.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QProcess>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtGui/QColor>
#include <QtGui/QImage>
#include <QtTest/QTest>
#include <atomic>
#include <thread>

namespace {

QByteArray describeResult(const dedup::MediaWorkerClient::Result& result)
{
  return QStringLiteral(
           "imageNull=%1 cancelled=%2 timedOut=%3 workerFailed=%4 errorCode=%5 protocolError=%6 "
           "workerStatus=%7 decodeRoute=%8 fallback=%9 elapsedMs=%10 responseBytes=%11 "
           "declaredPayload=%12")
    .arg(result.image.isNull())
    .arg(result.cancelled)
    .arg(result.timedOut)
    .arg(result.workerFailed)
    .arg(static_cast<int>(result.errorCode))
    .arg(result.protocolError.has_value() ? static_cast<int>(*result.protocolError) : -1)
    .arg(result.workerStatus.has_value() ? static_cast<int>(*result.workerStatus) : -1)
    .arg(static_cast<int>(result.decodeRoute))
    .arg(result.fallbackAttempted)
    .arg(result.elapsedMs)
    .arg(result.responseByteCount)
    .arg(result.declaredPayloadBytes)
    .toUtf8();
}

}  // namespace

class MediaWorkerClientTests final : public QObject
{
  Q_OBJECT

private slots:
  void decodesImageInWorker()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("source.png"));
    QImage source(320, 180, QImage::Format_ARGB32_Premultiplied);
    source.fill(QColor(QStringLiteral("#2f7f65")));
    QVERIFY(source.save(path, "PNG"));

    const dedup::MediaWorkerClient client;
    const auto result = client.decodeThumbnail(path, QSize(96, 96), dedup::MediaWorkerKind::Image);
    const QByteArray diagnostics = describeResult(result);
    QVERIFY2(!result.image.isNull(), diagnostics.constData());
    QVERIFY(result.image.width() <= 96);
    QVERIFY(result.image.height() <= 96);
    QVERIFY(!result.cancelled);
    QVERIFY(!result.timedOut);
    QVERIFY(!result.workerFailed);
    QVERIFY(result.elapsedMs >= 0);
  }

  void decodesImageInBackgroundPriorityWorker()
  {
    // During a scan the helper is launched with --background and enters
    // background CPU/I/O mode before decoding; the preview must still decode.
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("source.png"));
    QImage source(320, 180, QImage::Format_ARGB32_Premultiplied);
    source.fill(QColor(QStringLiteral("#65307f")));
    QVERIFY(source.save(path, "PNG"));

    dedup::MediaWorkerClient::Options options;
    options.backgroundPriority = std::make_shared<std::atomic_bool>(true);
    const dedup::MediaWorkerClient client(options);
    const auto result = client.decodeThumbnail(path, QSize(96, 96), dedup::MediaWorkerKind::Image);
    const QByteArray diagnostics = describeResult(result);
    QVERIFY2(!result.image.isNull(), diagnostics.constData());
    QVERIFY(result.image.width() <= 96);
    QVERIFY(result.image.height() <= 96);
    QVERIFY(!result.timedOut);
    QVERIFY(!result.workerFailed);
  }

  void decodesVideoInWorker()
  {
    QTemporaryDir directory;
    const QString path = dedup::test::createH264VideoFixture(&directory);
    QVERIFY(!path.isEmpty());

    const dedup::MediaWorkerClient client;
    const auto result = client.decodeThumbnail(path, QSize(96, 96), dedup::MediaWorkerKind::Video);
    const QByteArray diagnostics = describeResult(result);
    QVERIFY2(!result.image.isNull(), diagnostics.constData());
    QVERIFY(result.image.width() <= 96);
    QVERIFY(result.image.height() <= 96);
    QVERIFY(!result.cancelled);
    QVERIFY(!result.timedOut);
    QVERIFY(!result.workerFailed);
    QVERIFY(
      result.decodeRoute == dedup::MediaWorkerDecodeRoute::QtMultimedia
      || result.decodeRoute == dedup::MediaWorkerDecodeRoute::WindowsShell);
    QVERIFY(!result.fallbackAttempted || result.decodeRoute == dedup::MediaWorkerDecodeRoute::WindowsShell);
    QVERIFY(result.elapsedMs >= 0);
  }

#ifdef Q_OS_WIN
  void attemptsWindowsShellFallbackAfterVideoDecodeFailure()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("not-a-video.mov"));
    QFile source(path);
    QVERIFY(source.open(QIODevice::WriteOnly));
    QVERIFY(source.write("not a media stream") > 0);
    source.close();

    // This invalid MOV makes the primary decoder fail every time, so the Shell fallback is tried
    // without an installed MOV/HEVC codec or a user media file.
    const dedup::MediaWorkerClient client;
    const auto result = client.decodeThumbnail(path, QSize(96, 96), dedup::MediaWorkerKind::Video);
    const QByteArray diagnostics = describeResult(result);
    QVERIFY2(result.image.isNull(), diagnostics.constData());
    QVERIFY(result.fallbackAttempted);
    QVERIFY(!result.timedOut);
    QVERIFY(result.elapsedMs >= 0);
  }
#endif

  void unavailableInputFailsClosed()
  {
    const dedup::MediaWorkerClient client;
    const auto result = client.decodeThumbnail(
      QStringLiteral("Z:/not-present/secret-sentinel.png"),
      QSize(64, 64),
      dedup::MediaWorkerKind::Image);
    QVERIFY(result.image.isNull());
    QVERIFY(!result.cancelled);
    QVERIFY(!result.timedOut);
  }

  void preCancelledRequestReturnsPromptly()
  {
    std::atomic_bool cancelled = true;
    QElapsedTimer timer;
    timer.start();
    const dedup::MediaWorkerClient client;
    const auto result = client.decodeThumbnail(
      QStringLiteral("ignored.png"), QSize(64, 64), dedup::MediaWorkerKind::Image, &cancelled);
    QVERIFY(result.cancelled);
    QVERIFY(timer.elapsed() < 100);
  }

  void malformedWorkerResponseFailsClosed()
  {
    dedup::MediaWorkerClient::Options options;
    options.helperPath = QDir(QCoreApplication::applicationDirPath())
                           .filePath(QStringLiteral("fs_dedup_media_worker_malformed.exe"));
    options.imageTimeoutMs = 500;
    const dedup::MediaWorkerClient client(std::move(options));
    QElapsedTimer timer;
    timer.start();
    const auto result = client.decodeThumbnail(
      QStringLiteral("ignored.png"), QSize(64, 64), dedup::MediaWorkerKind::Image);
    QVERIFY(result.image.isNull());
    QVERIFY(result.workerFailed);
    QVERIFY(!result.timedOut);
    QVERIFY(timer.elapsed() < 1000);
  }

  void decodeDoesNotWaitForUnrelatedProcess()
  {
    // A process started while the client creates its pipes can inherit the reply pipe and keep it
    // open. The start delay sweeps over that short window.
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("source.png"));
    QImage source(64, 64, QImage::Format_RGB32);
    source.fill(Qt::red);
    QVERIFY(source.save(path, "PNG"));
    const QString hangingProgram = QDir(QCoreApplication::applicationDirPath())
                                     .filePath(QStringLiteral("fs_dedup_media_worker_hang.exe"));
    dedup::MediaWorkerClient::Options options;
    options.imageTimeoutMs = 10'000;
    const dedup::MediaWorkerClient client(options);
    for (int round = 0; round < 24; ++round)
    {
      std::atomic_bool go = false;
      std::atomic_bool decoded = false;
      dedup::MediaWorkerClient::Result result;
      std::jthread decode([&] {
        while (!go.load()) {}
        result = client.decodeThumbnail(path, QSize(64, 64), dedup::MediaWorkerKind::Image);
        decoded.store(true);
      });
      go.store(true);
      QElapsedTimer timer;
      timer.start();
      while (timer.nsecsElapsed() < round * 100'000LL) {}
      QProcess unrelated;
      unrelated.start(hangingProgram, QStringList{});
      const bool started = unrelated.waitForStarted();
      while (!decoded.load() && timer.elapsed() < 5'000) QThread::msleep(5);
      const bool finishedInTime = decoded.load();
      unrelated.kill();
      unrelated.waitForFinished();
      decode.join();
      QVERIFY(started);
      QVERIFY2(finishedInTime, qPrintable(QStringLiteral("round %1").arg(round)));
      QVERIFY2(!result.image.isNull(), describeResult(result).constData());
    }
  }

  void hungWorkerIsKilledAtDeadline()
  {
    dedup::MediaWorkerClient::Options options;
    options.helperPath = QDir(QCoreApplication::applicationDirPath())
                           .filePath(QStringLiteral("fs_dedup_media_worker_hang.exe"));
    options.imageTimeoutMs = 150;
    const dedup::MediaWorkerClient client(std::move(options));
    QElapsedTimer timer;
    timer.start();
    const auto result = client.decodeThumbnail(
      QStringLiteral("ignored.png"), QSize(64, 64), dedup::MediaWorkerKind::Image);
    QVERIFY(result.image.isNull());
    QVERIFY(result.timedOut);
    QVERIFY(timer.elapsed() < 1000);
  }
};

QTEST_GUILESS_MAIN(MediaWorkerClientTests)

#include "MediaWorkerClientTests.moc"
