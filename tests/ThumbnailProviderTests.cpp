#include "MediaTestFixture.h"
#include "ThumbnailProvider.h"

#include <QtConcurrent/QtConcurrentRun>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtGui/QColor>
#include <QtGui/QImage>
#include <QtQuick/QQuickImageResponse>
#include <QtQuick/QQuickTextureFactory>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>
#include <memory>
#include <vector>

namespace {

QString thumbnailId(
  const QString& path, const quint64 generation, const int width = 96, const int height = 96)
{
  const QByteArray encoded =
    path.toUtf8().toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
  return QString::fromLatin1(encoded)
         + QStringLiteral("?w=%1&h=%2&rev=fixture&gen=%3").arg(width).arg(height).arg(generation);
}

bool hasGreenCenter(const QImage& image)
{
  if (image.isNull())
  {
    return false;
  }
  const QColor sample = image.pixelColor(image.width() / 2, image.height() / 2);
  return sample.green() > sample.red() && sample.green() > sample.blue();
}

QString createImageFixture(QTemporaryDir* directory)
{
  if (directory == nullptr || !directory->isValid())
  {
    return {};
  }
  const QString path = QDir(directory->path()).filePath(QStringLiteral("source.png"));
  QImage source(1024, 768, QImage::Format_ARGB32_Premultiplied);
  source.fill(QColor(QStringLiteral("#214f72")));
  return source.save(path, "PNG") ? path : QString();
}

}  // namespace

class ThumbnailProviderTests final : public QObject
{
  Q_OBJECT

private slots:
  void concurrentPlaceholdersRenderAfterConstructorWarmUp()
  {
    // Must stay the first slot (first text draw in this process). It covers the contract only. The
    // race itself crashed nondeterministically before the fix (UAF in Qt's text gamma LUT).
    ThumbnailProvider provider;
    QList<QFuture<QImage>> futures;
    for (int i = 0; i < 32; ++i)
    {
      futures.append(QtConcurrent::run(
        &ThumbnailProvider::makeMediaPlaceholder,
        QStringLiteral("clip-%1.mp4").arg(i),
        i % 2 == 0 ? QSize(96, 96) : QSize(184, 184),
        true));
    }
    for (int i = 0; i < futures.size(); ++i)
    {
      const QImage image = futures[i].result();
      QVERIFY(!image.isNull());
      QCOMPARE(image.size(), i % 2 == 0 ? QSize(96, 96) : QSize(184, 184));
    }
  }

  void duplicateRequestsShareAdmission()
  {
    QTemporaryDir directory;
    const QString path = createImageFixture(&directory);
    QVERIFY(!path.isEmpty());
    ThumbnailProvider provider;
    const QString id = thumbnailId(path, 1);
    QQuickImageResponse* first = provider.requestImageResponse(id, QSize(96, 96));
    QQuickImageResponse* second = provider.requestImageResponse(id, QSize(96, 96));
    QSignalSpy firstFinished(first, &QQuickImageResponse::finished);
    QSignalSpy secondFinished(second, &QQuickImageResponse::finished);
    QCOMPARE(provider.diagnostics().admittedLoads, 1ULL);
    QVERIFY(!firstFinished.isEmpty() || firstFinished.wait(4000));
    QVERIFY(!secondFinished.isEmpty() || secondFinished.wait(4000));
    delete first;
    delete second;
  }

  void destructionDoesNotWaitForWorker()
  {
    QTemporaryDir directory;
    const QString path = createImageFixture(&directory);
    QVERIFY(!path.isEmpty());
    auto provider = std::make_unique<ThumbnailProvider>();
    QQuickImageResponse* response =
      provider->requestImageResponse(thumbnailId(path, 2), QSize(96, 96));
    QSignalSpy finished(response, &QQuickImageResponse::finished);
    QElapsedTimer timer;
    timer.start();
    provider.reset();
    QVERIFY2(timer.elapsed() < 100, "provider teardown must only close the callback gate");
    QVERIFY(!finished.isEmpty() || finished.wait(4000));
    delete response;
  }

  void newerGenerationStartsIndependentJob()
  {
    QTemporaryDir directory;
    const QString path = createImageFixture(&directory);
    QVERIFY(!path.isEmpty());
    ThumbnailProvider provider;
    QQuickImageResponse* oldResponse =
      provider.requestImageResponse(thumbnailId(path, 10), QSize(96, 96));
    QQuickImageResponse* newResponse =
      provider.requestImageResponse(thumbnailId(path, 11), QSize(96, 96));
    QSignalSpy oldFinished(oldResponse, &QQuickImageResponse::finished);
    QSignalSpy newFinished(newResponse, &QQuickImageResponse::finished);
    QCOMPARE(provider.diagnostics().admittedLoads, 2ULL);
    QVERIFY(!oldFinished.isEmpty() || oldFinished.wait(4000));
    QVERIFY(!newFinished.isEmpty() || newFinished.wait(4000));
    delete oldResponse;
    delete newResponse;
  }

  void requestAfterCancelledLoadDecodesAgain()
  {
    QTemporaryDir directory;
    const QString path = createImageFixture(&directory);
    QVERIFY(!path.isEmpty());
    ThumbnailProvider provider;
    const QString id = thumbnailId(path, 12);
    std::unique_ptr<QQuickImageResponse> scrolledAway(
      provider.requestImageResponse(id, QSize(96, 96)));
    QSignalSpy cancelled(scrolledAway.get(), &QQuickImageResponse::finished);
    scrolledAway->cancel();
    std::unique_ptr<QQuickImageResponse> scrolledBack(
      provider.requestImageResponse(id, QSize(96, 96)));
    QSignalSpy finished(scrolledBack.get(), &QQuickImageResponse::finished);
    QVERIFY(!finished.isEmpty() || finished.wait(4000));
    QVERIFY(!cancelled.isEmpty() || cancelled.wait(4000));
    QVERIFY2(scrolledBack->errorString().isEmpty(), qPrintable(scrolledBack->errorString()));
  }

  void videosWaitForTheirTurnInsteadOfFailing()
  {
    // The queue has to outlast the 4.5 s that a caller without a cancel token waits.
    QTemporaryDir directory;
    const QString path = dedup::test::createH264VideoFixture(&directory);
    QVERIFY(!path.isEmpty());
    ThumbnailProvider provider;
    std::vector<std::unique_ptr<QQuickImageResponse>> responses;
    int open = 0;
    for (int index = 0; index < 30; ++index)
    {
      const int width = 96 + index;
      responses.emplace_back(
        provider.requestImageResponse(thumbnailId(path, 100, width), QSize(width, 96)));
      ++open;
      connect(responses.back().get(), &QQuickImageResponse::finished, this, [&open] { --open; });
    }
    QTRY_COMPARE_WITH_TIMEOUT(open, 0, 60'000);
    for (const auto& response : responses)
      QVERIFY2(response->errorString().isEmpty(), qPrintable(response->errorString()));
  }

  void asyncVideoRequestDecodesH264InsteadOfReturningPlaceholder()
  {
    QTemporaryDir directory;
    const QString path = dedup::test::createH264VideoFixture(&directory);
    QVERIFY(!path.isEmpty());

    ThumbnailProvider provider;
    const QString id = thumbnailId(path, 20);
    std::unique_ptr<QQuickImageResponse> response(provider.requestImageResponse(id, QSize(96, 96)));
    QVERIFY(response != nullptr);
    QSignalSpy finished(response.get(), &QQuickImageResponse::finished);
    QVERIFY(!finished.isEmpty() || finished.wait(6000));

    std::unique_ptr<QQuickTextureFactory> texture(response->textureFactory());
    QVERIFY(texture != nullptr);
    const QImage image = texture->image();
    QVERIFY(!image.isNull());
    QCOMPARE(image.size(), QSize(96, 96));

    // The same synchronous request must hit the image the asynchronous production path already
    // loaded, without decoding again or using the failure cooldown.
    QSize actualSize;
    const QImage cachedImage = provider.requestImage(id, &actualSize, QSize(96, 96));
    QVERIFY(!cachedImage.isNull());
    QCOMPARE(actualSize, QSize(96, 96));
    QVERIFY(hasGreenCenter(cachedImage));
  }

  void highResolutionVideoDecodesAtBothUiSizes()
  {
    QTemporaryDir directory;
    const QString path = dedup::test::createH264VideoFixture(&directory);
    QVERIFY(!path.isEmpty());

    ThumbnailProvider provider;
    const QString groupId = thumbnailId(path, 21, 184, 184);
    QSize groupSize;
    const QImage groupImage = provider.requestImage(groupId, &groupSize, QSize(184, 184));
    QVERIFY(!groupImage.isNull());
    QCOMPARE(groupSize, QSize(184, 184));
    QVERIFY(hasGreenCenter(groupImage));

    const QString fileId = thumbnailId(path, 21, 320, 200);
    QSize fileSize;
    const QImage fileImage = provider.requestImage(fileId, &fileSize, QSize(320, 200));
    QVERIFY(!fileImage.isNull());
    QCOMPARE(fileSize, QSize(320, 200));
    QVERIFY(hasGreenCenter(fileImage));
  }

  void movContainerDecodesAtFileCardSize()
  {
    QTemporaryDir directory;
    const QString mp4Path = dedup::test::createH264VideoFixture(&directory);
    QVERIFY(!mp4Path.isEmpty());
    const QString movPath = QDir(directory.path()).filePath(QStringLiteral("source-4k.mov"));
    QVERIFY(QFile::copy(mp4Path, movPath));

    ThumbnailProvider provider;
    const QString id = thumbnailId(movPath, 22, 320, 200);
    QSize actualSize;
    const QImage image = provider.requestImage(id, &actualSize, QSize(320, 200));
    QVERIFY(!image.isNull());
    QCOMPARE(actualSize, QSize(320, 200));
    QVERIFY(hasGreenCenter(image));

    const QString uppercaseMovPath =
      QDir(directory.path()).filePath(QStringLiteral("source-uppercase.MOV"));
    QVERIFY(QFile::copy(mp4Path, uppercaseMovPath));
    QSize uppercaseSize;
    const QImage uppercaseImage = provider.requestImage(
      thumbnailId(uppercaseMovPath, 23, 184, 184), &uppercaseSize, QSize(184, 184));
    QVERIFY(!uppercaseImage.isNull());
    QCOMPARE(uppercaseSize, QSize(184, 184));
    QVERIFY(hasGreenCenter(uppercaseImage));
  }

  void asyncFailureIsReportedInsteadOfDisguisedAsDecodedPreview()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("missing.mov"));

    ThumbnailProvider provider;
    std::unique_ptr<QQuickImageResponse> response(
      provider.requestImageResponse(thumbnailId(path, 23, 184, 184), QSize(184, 184)));
    QVERIFY(response != nullptr);
    QSignalSpy finished(response.get(), &QQuickImageResponse::finished);
    QVERIFY(!finished.isEmpty() || finished.wait(4000));
    QVERIFY(!response->errorString().isEmpty());

    std::unique_ptr<QQuickTextureFactory> texture(response->textureFactory());
    QVERIFY(texture == nullptr);
  }

  void retryAttemptBypassesFailureBackoffAndUsesNormalSuccessCache()
  {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = QDir(directory.path()).filePath(QStringLiteral("source-4k.mp4"));
    const QString id = thumbnailId(path, 24, 184, 184);

    ThumbnailProvider provider;
    QSize firstSize;
    const QImage first = provider.requestImage(id, &firstSize, QSize(184, 184));
    QVERIFY(!first.isNull());
    QVERIFY(!hasGreenCenter(first));

    QCOMPARE(dedup::test::createH264VideoFixture(&directory), path);

    QSize backedOffSize;
    const QImage backedOff = provider.requestImage(id, &backedOffSize, QSize(184, 184));
    QVERIFY(!backedOff.isNull());
    QVERIFY(!hasGreenCenter(backedOff));

    QSize retriedSize;
    const QImage retried =
      provider.requestImage(id + QStringLiteral("&attempt=1"), &retriedSize, QSize(184, 184));
    QVERIFY(!retried.isNull());
    QCOMPARE(retriedSize, QSize(184, 184));
    QVERIFY(hasGreenCenter(retried));

    QSize cachedSize;
    const QImage cached = provider.requestImage(id, &cachedSize, QSize(184, 184));
    QVERIFY(hasGreenCenter(cached));
    QCOMPARE(cachedSize, QSize(184, 184));
  }
};

QTEST_MAIN(ThumbnailProviderTests)

#include "ThumbnailProviderTests.moc"
