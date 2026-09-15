#include "Diagnostics.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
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
    // The redacted value loses its quotes, so the lines are not parsed as JSON here.
    const QByteArray historyText = history.readAll();
    QVERIFY(historyText.contains("\"index\":299"));
    QVERIFY(historyText.contains("<path:redacted>"));
    QVERIFY(!historyText.contains("private"));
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
};

QTEST_GUILESS_MAIN(DiagnosticsTests)

#include "DiagnosticsTests.moc"
