#include "Diagnostics.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QTemporaryDir>
#include <QtTest/QTest>

namespace {

void discardMessage(QtMsgType, const QMessageLogContext&, const QString&)
{}

class MessageHandlerScope final
{
public:
  MessageHandlerScope() : m_previous(qInstallMessageHandler(discardMessage))
  {}

  ~MessageHandlerScope()
  {
    dedup::diagnostics::shutdown();
    qInstallMessageHandler(m_previous);
  }

private:
  QtMessageHandler m_previous = nullptr;
};

}  // namespace

class DiagnosticsTests final : public QObject
{
  Q_OBJECT

private slots:
  void cleanup()
  {
    dedup::diagnostics::shutdown();
    dedup::diagnostics::clearCurrentOperationId();
  }

  void writesRedactedCorrelatedRecord()
  {
    MessageHandlerScope handlers;
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    dedup::diagnostics::Options options;
    options.directory = directory.path();
    QString error;
    QVERIFY2(dedup::diagnostics::initialize(options, &error), qPrintable(error));
    const QString operationId = dedup::diagnostics::createOperationId(QStringLiteral("scan"));
    {
      dedup::diagnostics::OperationScope operation(operationId);
      qCWarning(dedup::diagnostics::scan).noquote()
        << "Unable to read C:\\private\\account\\photo.png";
    }
    const QString logPath = dedup::diagnostics::activeLogFilePath();
    dedup::diagnostics::shutdown();

    QFile log(logPath);
    QVERIFY(log.open(QIODevice::ReadOnly));
    const QJsonDocument document = QJsonDocument::fromJson(log.readLine());
    QVERIFY(document.isObject());
    const QJsonObject record = document.object();
    QCOMPARE(record.value(QStringLiteral("category")).toString(), QStringLiteral("fsdedup.scan"));
    QCOMPARE(record.value(QStringLiteral("operation_id")).toString(), operationId);
    const QString message = record.value(QStringLiteral("message")).toString();
    QVERIFY(!message.contains(QStringLiteral("private"), Qt::CaseInsensitive));
    QVERIFY(message.contains(QStringLiteral("<path:redacted>")));
  }

  void rotatesAtBoundedSize()
  {
    MessageHandlerScope handlers;
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    dedup::diagnostics::Options options;
    options.directory = directory.path();
    QString error;
    QVERIFY2(dedup::diagnostics::initialize(options, &error), qPrintable(error));
    const QString payload(63 * 1024, QLatin1Char('x'));
    for (int index = 0; index < 90; ++index)
    {
      qCInfo(dedup::diagnostics::scheduler).noquote() << index << payload;
    }
    const QString logPath = dedup::diagnostics::activeLogFilePath();
    dedup::diagnostics::shutdown();
    QVERIFY(QFileInfo::exists(logPath + QStringLiteral(".1")));
    QVERIFY(QFileInfo(logPath).size() <= dedup::diagnostics::MaxLogFileBytes);
  }

  void scanHistoryIsSeparateBoundedFile()
  {
    MessageHandlerScope handlers;
    const QString historyName = QStringLiteral("scan-history.jsonl");
    // Without diagnostics the record is dropped, not written next to the process.
    dedup::diagnostics::appendScanHistory(QJsonObject{{QStringLiteral("index"), -1}});
    QVERIFY(!QFileInfo::exists(QDir::current().filePath(historyName)));

    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    dedup::diagnostics::Options options;
    options.directory = directory.path();
    QString error;
    QVERIFY2(dedup::diagnostics::initialize(options, &error), qPrintable(error));
    const QString filler(4 * 1024, QLatin1Char('x'));
    for (int index = 0; index < 300; ++index)
    {
      dedup::diagnostics::appendScanHistory(QJsonObject{
        {QStringLiteral("index"), index},
        {QStringLiteral("filler"), filler},
        {QStringLiteral("sample"), QStringLiteral("C:/private/account/photo.png")}});
    }
    dedup::diagnostics::shutdown();

    // 300 records of about 4 KiB need exactly one rotation of the 1 MiB file.
    const QString historyPath = QDir(directory.path()).filePath(historyName);
    QVERIFY(QFileInfo::exists(historyPath + QStringLiteral(".1")));
    QVERIFY(!QFileInfo::exists(historyPath + QStringLiteral(".2")));
    QVERIFY(
      QFileInfo(historyPath + QStringLiteral(".1")).size()
      <= dedup::diagnostics::MaxScanHistoryFileBytes);
    QVERIFY(QFileInfo(historyPath).size() <= dedup::diagnostics::MaxScanHistoryFileBytes);
    QFile history(historyPath);
    QVERIFY(history.open(QIODevice::ReadOnly));
    const QList<QByteArray> lines = history.readAll().split('\n');
    bool sawLast = false;
    for (const QByteArray& rawLine : lines)
    {
      if (rawLine.isEmpty())
      {
        continue;
      }
      QJsonParseError parseError{};
      const QJsonDocument document = QJsonDocument::fromJson(rawLine, &parseError);
      QVERIFY2(parseError.error == QJsonParseError::NoError && document.isObject(),
               qPrintable(parseError.errorString()));
      const QJsonObject object = document.object();
      QCOMPARE(object.value(QStringLiteral("sample")).toString(), QStringLiteral("<path:redacted>"));
      QVERIFY(!rawLine.contains("private"));
      if (object.value(QStringLiteral("index")).toInt() == 299)
      {
        sawLast = true;
      }
    }
    QVERIFY(sawLast);
  }

  void scanHistoryRedactsNestedFieldsWhilePreservingValidJson()
  {
    MessageHandlerScope handlers;
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    dedup::diagnostics::Options options;
    options.directory = directory.path();
    QString error;
    QVERIFY2(dedup::diagnostics::initialize(options, &error), qPrintable(error));

    dedup::diagnostics::appendScanHistory(QJsonObject{
      {QStringLiteral("win_path"), QStringLiteral("C:\\private\\user\\photo.jpg")},
      {QStringLiteral("unc_path"), QStringLiteral("\\\\fileserver\\secret\\clip.mp4")},
      {QStringLiteral("unix_path"), QStringLiteral("/home/secret/archive.png")},
      {QStringLiteral("quoted_msg"),
       QStringLiteral("Failed to read \"D:/secret/folder/image.png\" on retry")},
      {QStringLiteral("C:/secret/key"), QStringLiteral("value")},
      {QStringLiteral("nested"),
       QJsonObject{{QStringLiteral("target"), QStringLiteral("E:/confidential/item.jpg")},
                   {QStringLiteral("count"), 7}}},
      {QStringLiteral("items"),
       QJsonArray{QStringLiteral("F:\\hidden\\a.jpg"), QStringLiteral("ok"), 42}}});
    dedup::diagnostics::shutdown();

    QFile history(QDir(directory.path()).filePath(QStringLiteral("scan-history.jsonl")));
    QVERIFY(history.open(QIODevice::ReadOnly));
    const QByteArray rawLine = history.readLine().trimmed();
    QVERIFY(!rawLine.isEmpty());
    QVERIFY(!rawLine.contains("private"));
    QVERIFY(!rawLine.contains("secret"));
    QVERIFY(!rawLine.contains("confidential"));
    QVERIFY(!rawLine.contains("hidden"));
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(rawLine, &parseError);
    QVERIFY2(parseError.error == QJsonParseError::NoError && document.isObject(),
             qPrintable(parseError.errorString()));
    const QJsonObject object = document.object();
    QCOMPARE(object.value(QStringLiteral("win_path")).toString(), QStringLiteral("<path:redacted>"));
    QCOMPARE(object.value(QStringLiteral("unc_path")).toString(), QStringLiteral("<path:redacted>"));
    QCOMPARE(object.value(QStringLiteral("unix_path")).toString(), QStringLiteral("<path:redacted>"));
    QCOMPARE(object.value(QStringLiteral("quoted_msg")).toString(),
             QStringLiteral("Failed to read <path:redacted> on retry"));
    QCOMPARE(object.value(QStringLiteral("<path:redacted>")).toString(), QStringLiteral("value"));
    const QJsonObject nested = object.value(QStringLiteral("nested")).toObject();
    QCOMPARE(nested.value(QStringLiteral("target")).toString(), QStringLiteral("<path:redacted>"));
    QCOMPARE(nested.value(QStringLiteral("count")).toInt(), 7);
    const QJsonArray items = object.value(QStringLiteral("items")).toArray();
    QCOMPARE(items.size(), 3);
    QCOMPARE(items.at(0).toString(), QStringLiteral("<path:redacted>"));
    QCOMPARE(items.at(1).toString(), QStringLiteral("ok"));
    QCOMPARE(items.at(2).toInt(), 42);
    QVERIFY(!object.value(QStringLiteral("timestamp_utc")).toString().isEmpty());
  }

  void scanHistoryRotatesAcrossMultipleBoundedArchives()
  {
    MessageHandlerScope handlers;
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    dedup::diagnostics::Options options;
    options.directory = directory.path();
    QString error;
    QVERIFY2(dedup::diagnostics::initialize(options, &error), qPrintable(error));

    // Each record is ~64 KiB (~16 per 1 MiB file). Writing across ScanHistoryFileCount + 2
    // rotations exercises archive shifting and oldest-archive eviction cleanly.
    const QString filler(64 * 1024, QLatin1Char('y'));
    const int totalRecords = (dedup::diagnostics::ScanHistoryFileCount + 2) * 16;
    for (int index = 0; index < totalRecords; ++index)
    {
      dedup::diagnostics::appendScanHistory(QJsonObject{
        {QStringLiteral("index"), index},
        {QStringLiteral("filler"), filler},
        {QStringLiteral("sample"), QStringLiteral("C:/private/rot/%1.png").arg(index)}});
    }
    dedup::diagnostics::shutdown();

    const QString historyPath =
      QDir(directory.path()).filePath(QStringLiteral("scan-history.jsonl"));
    QVERIFY(QFileInfo::exists(historyPath));
    QVERIFY(QFileInfo(historyPath).size() <= dedup::diagnostics::MaxScanHistoryFileBytes);
    for (int archiveIndex = 1; archiveIndex < dedup::diagnostics::ScanHistoryFileCount;
         ++archiveIndex)
    {
      const QString archivePath = historyPath + QStringLiteral(".%1").arg(archiveIndex);
      QVERIFY2(QFileInfo::exists(archivePath), qPrintable(archivePath));
      QVERIFY(QFileInfo(archivePath).size() <= dedup::diagnostics::MaxScanHistoryFileBytes);
    }
    QVERIFY(!QFileInfo::exists(
      historyPath + QStringLiteral(".%1").arg(dedup::diagnostics::ScanHistoryFileCount)));

    QFile newest(historyPath);
    QVERIFY(newest.open(QIODevice::ReadOnly));
    const QByteArray firstLine = newest.readLine().trimmed();
    QJsonParseError parseError{};
    const QJsonDocument parsed = QJsonDocument::fromJson(firstLine, &parseError);
    QVERIFY2(parseError.error == QJsonParseError::NoError && parsed.isObject(),
             qPrintable(parseError.errorString()));
    QCOMPARE(parsed.object().value(QStringLiteral("sample")).toString(),
             QStringLiteral("<path:redacted>"));
  }

  void rejectsNetworkOrUrlDestination()
  {
    MessageHandlerScope handlers;
    dedup::diagnostics::Options options;
    options.directory = QStringLiteral("https://example.invalid/logs");
    QString error;
    QVERIFY(!dedup::diagnostics::initialize(options, &error));
    QVERIFY(!error.isEmpty());
    QVERIFY(!dedup::diagnostics::isInitialized());
  }

  void singlePassSanitizationAndFlushSemantics()
  {
    MessageHandlerScope handlers;
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    dedup::diagnostics::Options options;
    options.directory = directory.path();
    QString error;
    QVERIFY2(dedup::diagnostics::initialize(options, &error), qPrintable(error));
    const QString logPath = dedup::diagnostics::activeLogFilePath();

    const QString rawInfo =
      QStringLiteral("info C:\\secret\\a.jpg \\\\srv\\share\\b.jpg /home/secret/c.jpg \"D:/q/d.jpg\"");
    const QString expectedInfo = dedup::diagnostics::sanitizeMessage(rawInfo);
    qCInfo(dedup::diagnostics::scan).noquote() << rawInfo;
    qCWarning(dedup::diagnostics::scan).noquote() << "warn E:\\private\\w.jpg";
    qCCritical(dedup::diagnostics::scan).noquote() << "crit F:\\private\\c.jpg";
    const QString oversized =
      QStringLiteral("C:\\secret\\big.jpg, ") + QString(70 * 1024, QLatin1Char('z'));
    qCInfo(dedup::diagnostics::scan).noquote() << oversized;

    // Records must already be readable from diagnostics.jsonl before shutdown().
    {
      QFile liveLog(logPath);
      QVERIFY(liveLog.open(QIODevice::ReadOnly));
      const QList<QByteArray> liveLines = liveLog.readAll().trimmed().split('\n');
      QCOMPARE(liveLines.size(), 4);

      const QJsonObject infoRec = QJsonDocument::fromJson(liveLines.at(0)).object();
      QCOMPARE(infoRec.value(QStringLiteral("level")).toString(), QStringLiteral("info"));
      QCOMPARE(infoRec.value(QStringLiteral("message")).toString(), expectedInfo);
      QVERIFY(!infoRec.value(QStringLiteral("message")).toString().contains(QStringLiteral("secret")));

      const QJsonObject warnRec = QJsonDocument::fromJson(liveLines.at(1)).object();
      QCOMPARE(warnRec.value(QStringLiteral("level")).toString(), QStringLiteral("warning"));
      QVERIFY(!warnRec.value(QStringLiteral("message")).toString().contains(QStringLiteral("private")));
      QVERIFY(warnRec.value(QStringLiteral("message")).toString().contains(QStringLiteral("<path:redacted>")));

      const QJsonObject critRec = QJsonDocument::fromJson(liveLines.at(2)).object();
      QCOMPARE(critRec.value(QStringLiteral("level")).toString(), QStringLiteral("critical"));
      QVERIFY(!critRec.value(QStringLiteral("message")).toString().contains(QStringLiteral("private")));

      const QJsonObject truncRec = QJsonDocument::fromJson(liveLines.at(3)).object();
      QCOMPARE(truncRec.value(QStringLiteral("message_truncated")).toBool(), true);
      QVERIFY(truncRec.value(QStringLiteral("message")).toString().endsWith(QStringLiteral(" [truncated]")));
      QVERIFY(!truncRec.value(QStringLiteral("message")).toString().contains(QStringLiteral("secret")));
    }

    dedup::diagnostics::shutdown();
    QVERIFY(!dedup::diagnostics::isInitialized());
  }
};

QTEST_GUILESS_MAIN(DiagnosticsTests)

#include "DiagnosticsTests.moc"
