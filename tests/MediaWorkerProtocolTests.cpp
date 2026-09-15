#include "MediaWorkerProtocol.h"

#include <QtTest/QTest>

class MediaWorkerProtocolTests final : public QObject
{
  Q_OBJECT

private slots:
  void requestRoundTrip();
  void responseRoundTrip();
  void legacyResponseDefaultsDiagnostics();
  void malformedFramesFailClosed();
  void oversizedAndInvalidFieldsAreRejected();
};

void MediaWorkerProtocolTests::requestRoundTrip()
{
  const dedup::MediaWorkerRequest request{
    dedup::MediaWorkerKind::Image, QStringLiteral("C:/fixture/sample.jpg"), QSize(320, 200)};
  auto encoded = dedup::encodeMediaWorkerRequest(request);
  QVERIFY(encoded.has_value());
  auto decoded = dedup::decodeMediaWorkerRequest(*encoded);
  QVERIFY(decoded.has_value());
  QCOMPARE(decoded->kind, request.kind);
  QCOMPARE(decoded->path, request.path);
  QCOMPARE(decoded->targetSize, request.targetSize);
}

void MediaWorkerProtocolTests::responseRoundTrip()
{
  const dedup::MediaWorkerResponse response{
    dedup::MediaWorkerStatus::Ok,
    QSize(2, 3),
    QByteArray("png-bytes"),
    dedup::MediaWorkerDecodeRoute::WindowsShell,
    true};
  auto encoded = dedup::encodeMediaWorkerResponse(response);
  QVERIFY(encoded.has_value());
  auto decoded = dedup::decodeMediaWorkerResponse(*encoded);
  QVERIFY(decoded.has_value());
  QCOMPARE(decoded->status, response.status);
  QCOMPARE(decoded->imageSize, response.imageSize);
  QCOMPARE(decoded->pngBytes, response.pngBytes);
  QCOMPARE(decoded->decodeRoute, response.decodeRoute);
  QCOMPARE(decoded->fallbackAttempted, response.fallbackAttempted);
}

void MediaWorkerProtocolTests::legacyResponseDefaultsDiagnostics()
{
  auto encoded = dedup::encodeMediaWorkerResponse(
    {dedup::MediaWorkerStatus::DecodeFailed, {}, {}});
  QVERIFY(encoded.has_value());
  // Version 1 responses without the optional diagnostics trailer remain
  // readable by the current client.
  encoded->chop(2);
  const quint32 payloadBytes = static_cast<quint32>(encoded->size() - 12);
  (*encoded)[8] = static_cast<char>(payloadBytes & 0xffU);
  (*encoded)[9] = static_cast<char>((payloadBytes >> 8U) & 0xffU);
  (*encoded)[10] = static_cast<char>((payloadBytes >> 16U) & 0xffU);
  (*encoded)[11] = static_cast<char>((payloadBytes >> 24U) & 0xffU);
  const auto decoded = dedup::decodeMediaWorkerResponse(*encoded);
  QVERIFY(decoded.has_value());
  QCOMPARE(decoded->decodeRoute, dedup::MediaWorkerDecodeRoute::Unknown);
  QVERIFY(!decoded->fallbackAttempted);
}

void MediaWorkerProtocolTests::malformedFramesFailClosed()
{
  QVERIFY(!dedup::decodeMediaWorkerRequest(QByteArray("short")).has_value());
  auto valid = dedup::encodeMediaWorkerRequest(
    {dedup::MediaWorkerKind::Image, QStringLiteral("C:/a.jpg"), QSize(64, 64)});
  QVERIFY(valid.has_value());
  QByteArray badMagic = *valid;
  badMagic[0] = 'X';
  QVERIFY(!dedup::decodeMediaWorkerRequest(badMagic).has_value());
  QByteArray trailing = *valid;
  trailing.append('x');
  QVERIFY(!dedup::decodeMediaWorkerRequest(trailing).has_value());
  QByteArray truncated = valid->chopped(1);
  QVERIFY(!dedup::decodeMediaWorkerRequest(truncated).has_value());
}

void MediaWorkerProtocolTests::oversizedAndInvalidFieldsAreRejected()
{
  QVERIFY(
    !dedup::encodeMediaWorkerRequest({dedup::MediaWorkerKind::Image, QString(), QSize(64, 64)})
       .has_value());
  QVERIFY(!dedup::encodeMediaWorkerRequest(
             {dedup::MediaWorkerKind::Image, QStringLiteral("C:/a.jpg"), QSize(4096, 64)})
             .has_value());
  dedup::MediaWorkerResponse oversized;
  oversized.status = dedup::MediaWorkerStatus::Ok;
  oversized.imageSize = QSize(64, 64);
  oversized.pngBytes.resize(static_cast<qsizetype>(dedup::MediaWorkerMaxFrameBytes));
  QVERIFY(!dedup::encodeMediaWorkerResponse(oversized).has_value());
}

QTEST_GUILESS_MAIN(MediaWorkerProtocolTests)

#include "MediaWorkerProtocolTests.moc"
