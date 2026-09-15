#include "WindowsLocator.h"

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QStringView>
#include <QtTest/QTest>
#include <utility>

namespace {

using ErrorCode = dedup::PathSyntaxError::Code;

QString withEmbeddedCodeUnit(QString prefix, ushort codeUnit, QString suffix = {})
{
  prefix += QChar(codeUnit);
  prefix += suffix;
  return prefix;
}

void expectRejected(QStringView input, ErrorCode code)
{
  const auto result = dedup::parseWindowsAbsoluteLocator(input);
  QVERIFY2(!result, qPrintable(QStringLiteral("Unexpectedly accepted: %1").arg(input)));
  QCOMPARE(result.error().code, code);
}

}  // namespace

class WindowsLocatorTests : public QObject
{
  Q_OBJECT

private slots:
  void acceptsSupportedAbsoluteForms_data();
  void acceptsSupportedAbsoluteForms();
  void preservesComponentCaseInBinaryIdentity();
  void acceptsLongDriveAndUncLocators();
  void rejectsUnsupportedOrUnsafeSyntax_data();
  void rejectsUnsupportedOrUnsafeSyntax();
  void validatesOneThroughEightLeadingSeparators();
  void rejectsRawUtf16Hazards();
  void literalComponentRejectsSeparatorsAndUtf16Hazards();
};

void WindowsLocatorTests::acceptsSupportedAbsoluteForms_data()
{
  QTest::addColumn<QString>("input");
  QTest::addColumn<QString>("canonical");
  QTest::addColumn<int>("kind");
  QTest::addColumn<bool>("extended");

  QTest::newRow("drive-root") << QStringLiteral("c:\\") << QStringLiteral("C:/")
                              << static_cast<int>(dedup::NormalizedLocator::Kind::Drive) << false;
  QTest::newRow("drive-mixed-separators")
    << QStringLiteral("d:/MiXeD\\Folder/file.txt") << QStringLiteral("D:/MiXeD/Folder/file.txt")
    << static_cast<int>(dedup::NormalizedLocator::Kind::Drive) << false;
  QTest::newRow("drive-dot-components")
    << QStringLiteral("c:\\alpha\\.\\beta\\..\\Gamma") << QStringLiteral("C:/alpha/Gamma")
    << static_cast<int>(dedup::NormalizedLocator::Kind::Drive) << false;
  QTest::newRow("unc-root") << QStringLiteral("\\\\Server\\Share")
                            << QStringLiteral("//Server/Share")
                            << static_cast<int>(dedup::NormalizedLocator::Kind::Unc) << false;
  QTest::newRow("unc-child") << QStringLiteral("//Server/Share/MiXeD.bin")
                             << QStringLiteral("//Server/Share/MiXeD.bin")
                             << static_cast<int>(dedup::NormalizedLocator::Kind::Unc) << false;
  QTest::newRow("extended-drive") << QStringLiteral("\\\\?\\c:\\Long\\MiXeD.txt")
                                  << QStringLiteral("C:/Long/MiXeD.txt")
                                  << static_cast<int>(dedup::NormalizedLocator::Kind::Drive)
                                  << true;
  QTest::newRow("extended-unc") << QStringLiteral("\\\\?\\UNC\\Server\\Share\\Long\\MiXeD.txt")
                                << QStringLiteral("//Server/Share/Long/MiXeD.txt")
                                << static_cast<int>(dedup::NormalizedLocator::Kind::Unc) << true;
}

void WindowsLocatorTests::acceptsSupportedAbsoluteForms()
{
  QFETCH(QString, input);
  QFETCH(QString, canonical);
  QFETCH(int, kind);
  QFETCH(bool, extended);

  const auto result = dedup::parseWindowsAbsoluteLocator(input);
  const QString failure = result ? QString() : dedup::pathSyntaxErrorName(result.error());
  QVERIFY2(result, qPrintable(failure));
  QCOMPARE(result->lexical(), canonical);
  QCOMPARE(static_cast<int>(result->kind()), kind);
  QCOMPARE(result->wasExtended(), extended);
  QCOMPARE(result->isNetwork(), kind == static_cast<int>(dedup::NormalizedLocator::Kind::Unc));
  QVERIFY(!result->binaryKey().isEmpty());
  QCOMPARE(result->binaryKey().size(), 4 + result->lexical().size() * 2);
  QCOMPARE(result->binaryKey().first(2), QByteArrayLiteral("WL"));
  QCOMPARE(static_cast<unsigned char>(result->binaryKey().at(2)), 1U);
  QCOMPARE(static_cast<unsigned char>(result->binaryKey().at(3)), static_cast<unsigned char>(kind));

  const auto canonicalRoundTrip = dedup::parseWindowsAbsoluteLocator(result->lexical());
  QVERIFY(canonicalRoundTrip);
  QCOMPARE(canonicalRoundTrip->lexical(), result->lexical());
  QCOMPARE(canonicalRoundTrip->binaryKey(), result->binaryKey());
}

void WindowsLocatorTests::preservesComponentCaseInBinaryIdentity()
{
  const auto lower = dedup::parseWindowsAbsoluteLocator(QStringLiteral("c:\\Root\\file.txt"));
  const auto upper = dedup::parseWindowsAbsoluteLocator(QStringLiteral("C:/Root/File.txt"));
  const auto equivalent = dedup::parseWindowsAbsoluteLocator(QStringLiteral("c:/Root\\file.txt"));
  QVERIFY(lower);
  QVERIFY(upper);
  QVERIFY(equivalent);

  QCOMPARE(lower->lexical(), QStringLiteral("C:/Root/file.txt"));
  QCOMPARE(upper->lexical(), QStringLiteral("C:/Root/File.txt"));
  QVERIFY(lower->binaryKey() != upper->binaryKey());
  QCOMPARE(lower->binaryKey(), equivalent->binaryKey());
}

void WindowsLocatorTests::acceptsLongDriveAndUncLocators()
{
  const QString component(100, QLatin1Char('a'));
  const QString drive = QStringLiteral("\\\\?\\c:\\") + component + QLatin1Char('\\') + component
                        + QLatin1Char('\\') + component;
  const QString unc = QStringLiteral("\\\\?\\UNC\\Server\\Share\\") + component + QLatin1Char('\\')
                      + component + QLatin1Char('\\') + component;
  const QString ordinaryDrive = QStringLiteral("c:\\") + component + QLatin1Char('\\') + component
                                + QLatin1Char('\\') + component;
  const QString ordinaryUnc = QStringLiteral("\\\\Server\\Share\\") + component + QLatin1Char('\\')
                              + component + QLatin1Char('\\') + component;

  const auto driveResult = dedup::parseWindowsAbsoluteLocator(drive);
  const auto uncResult = dedup::parseWindowsAbsoluteLocator(unc);
  const auto ordinaryDriveResult = dedup::parseWindowsAbsoluteLocator(ordinaryDrive);
  const auto ordinaryUncResult = dedup::parseWindowsAbsoluteLocator(ordinaryUnc);
  QVERIFY(driveResult);
  QVERIFY(uncResult);
  QVERIFY(ordinaryDriveResult);
  QVERIFY(ordinaryUncResult);
  QVERIFY(driveResult->lexical().size() > 260);
  QVERIFY(uncResult->lexical().size() > 260);
  QCOMPARE(driveResult->binaryKey(), ordinaryDriveResult->binaryKey());
  QCOMPARE(uncResult->binaryKey(), ordinaryUncResult->binaryKey());
  QVERIFY(driveResult->nativeText().startsWith(QStringLiteral("\\\\?\\C:\\")));
  QVERIFY(uncResult->nativeText().startsWith(QStringLiteral("\\\\?\\UNC\\Server\\Share\\")));
  QVERIFY(ordinaryDriveResult->nativeText().startsWith(QStringLiteral("\\\\?\\C:\\")));
  QVERIFY(
    ordinaryUncResult->nativeText().startsWith(QStringLiteral("\\\\?\\UNC\\Server\\Share\\")));
  QVERIFY(!driveResult->isNetwork());
  QVERIFY(uncResult->isNetwork());
}

void WindowsLocatorTests::rejectsUnsupportedOrUnsafeSyntax_data()
{
  QTest::addColumn<QString>("input");
  QTest::addColumn<int>("errorCode");

  const auto row = [](const char* name, QString input, ErrorCode code) {
    QTest::newRow(name) << std::move(input) << static_cast<int>(code);
  };

  row("empty", QString(), ErrorCode::Empty);
  row("relative", QStringLiteral("folder/file.txt"), ErrorCode::Relative);
  row("dot-relative", QStringLiteral(".\\file.txt"), ErrorCode::Relative);
  row("drive-relative", QStringLiteral("C:file.txt"), ErrorCode::DriveRelative);
  row("bare-drive", QStringLiteral("C:"), ErrorCode::DriveRelative);
  row("extended-bare-drive", QStringLiteral("\\\\?\\C:"), ErrorCode::DriveRelative);
  row("rooted-without-drive", QStringLiteral("\\file.txt"), ErrorCode::RootedWithoutDrive);
  row("device-namespace", QStringLiteral("\\\\.\\C:\\file.txt"), ErrorCode::UnsupportedNamespace);
  row("physical-device", QStringLiteral("\\\\.\\PhysicalDrive0"), ErrorCode::UnsupportedNamespace);
  row("pipe-namespace", QStringLiteral("\\\\?\\PIPE\\name"), ErrorCode::UnsupportedNamespace);
  row(
    "globalroot-namespace",
    QStringLiteral("\\\\?\\GLOBALROOT\\Device\\HarddiskVolume1\\file"),
    ErrorCode::UnsupportedNamespace);
  row(
    "volume-guid-namespace",
    QStringLiteral("\\\\?\\Volume{01234567-89ab-cdef-0123-456789abcdef}\\file"),
    ErrorCode::UnsupportedNamespace);
  row("unc-no-share", QStringLiteral("\\\\server"), ErrorCode::MalformedUnc);
  row("unc-empty-share", QStringLiteral("\\\\server\\"), ErrorCode::MalformedUnc);
  row("unc-double-root-separator", QStringLiteral("\\\\server\\\\share"), ErrorCode::MalformedUnc);
  row("unc-dot-server", QStringLiteral("\\\\.\\share"), ErrorCode::UnsupportedNamespace);
  row("unc-dot-dot-server", QStringLiteral("\\\\..\\share"), ErrorCode::MalformedUnc);
  row(
    "unc-pipe-share",
    QStringLiteral("\\\\server\\PiPe\\endpoint"),
    ErrorCode::UnsupportedNamespace);
  row(
    "unc-mailslot-share",
    QStringLiteral("\\\\server\\MAILSLOT\\endpoint"),
    ErrorCode::UnsupportedNamespace);
  row("extended-unc-no-share", QStringLiteral("\\\\?\\UNC\\server"), ErrorCode::MalformedUnc);
  row("extended-unc-prefix-only", QStringLiteral("\\\\?\\UNC"), ErrorCode::MalformedUnc);
  row("extended-unc-dot-server", QStringLiteral("\\\\?\\UNC\\.\\share"), ErrorCode::MalformedUnc);
  row(
    "extended-unc-dot-dot-server",
    QStringLiteral("\\\\?\\UNC\\..\\share"),
    ErrorCode::MalformedUnc);
  row(
    "extended-unc-pipe-share",
    QStringLiteral("\\\\?\\UNC\\server\\pipe\\endpoint"),
    ErrorCode::UnsupportedNamespace);
  row(
    "extended-unc-mailslot-share",
    QStringLiteral("\\\\?\\UNC\\server\\mAiLsLoT\\endpoint"),
    ErrorCode::UnsupportedNamespace);
  row("ads", QStringLiteral("C:\\file.txt:stream"), ErrorCode::AlternateDataStream);
  row("ads-in-directory", QStringLiteral("C:\\dir:name\\file"), ErrorCode::AlternateDataStream);
  row("reserved-nul", QStringLiteral("C:\\NUL"), ErrorCode::ReservedDosName);
  row("reserved-con-extension", QStringLiteral("C:\\con.txt"), ErrorCode::ReservedDosName);
  row("reserved-com", QStringLiteral("C:\\COM1"), ErrorCode::ReservedDosName);
  row("reserved-lpt-extension", QStringLiteral("C:\\lpt9.log"), ErrorCode::ReservedDosName);
  row("reserved-conin", QStringLiteral("C:\\CONIN$"), ErrorCode::ReservedDosName);
  row("reserved-conout", QStringLiteral("C:\\conout$.txt"), ErrorCode::ReservedDosName);
  row("reserved-clock", QStringLiteral("C:\\CLOCK$"), ErrorCode::ReservedDosName);
  row("root-escape", QStringLiteral("C:\\..\\file"), ErrorCode::RootEscape);
  row("nested-root-escape", QStringLiteral("C:\\dir\\..\\..\\file"), ErrorCode::RootEscape);
  row("unc-root-escape", QStringLiteral("\\\\server\\share\\..\\file"), ErrorCode::RootEscape);
  row("trailing-dot", QStringLiteral("C:\\directory.\\file"), ErrorCode::TrailingDotOrSpace);
  row("trailing-space", QStringLiteral("C:\\directory \\file"), ErrorCode::TrailingDotOrSpace);
  row("wildcard", QStringLiteral("C:\\bad*name\\file"), ErrorCode::InvalidCharacter);
  row("question-mark", QStringLiteral("C:\\bad?name\\file"), ErrorCode::InvalidCharacter);
  row("angle-bracket", QStringLiteral("C:\\bad<name\\file"), ErrorCode::InvalidCharacter);
  row("pipe", QStringLiteral("C:\\bad|name\\file"), ErrorCode::InvalidCharacter);
  row("quote", QStringLiteral("C:\\bad\"name\\file"), ErrorCode::InvalidCharacter);
}

void WindowsLocatorTests::rejectsUnsupportedOrUnsafeSyntax()
{
  QFETCH(QString, input);
  QFETCH(int, errorCode);
  expectRejected(input, static_cast<ErrorCode>(errorCode));
}

void WindowsLocatorTests::validatesOneThroughEightLeadingSeparators()
{
  const auto verifyLeadingSeparators = [](const QChar separator, const QString& tail) {
    for (int count = 1; count <= 8; ++count)
    {
      const QString input(count, separator);
      const auto result = dedup::parseWindowsAbsoluteLocator(input + tail);
      if (count == 2)
      {
        QVERIFY(result);
        QCOMPARE(result->lexical(), QStringLiteral("//server/share/file.txt"));
      }
      else
      {
        QVERIFY(!result);
        QCOMPARE(
          result.error().code,
          count == 1 ? ErrorCode::RootedWithoutDrive : ErrorCode::ExcessLeadingSeparators);
      }
    }
  };

  verifyLeadingSeparators(QLatin1Char('/'), QStringLiteral("server/share/file.txt"));
  verifyLeadingSeparators(QLatin1Char('\\'), QStringLiteral("server\\share\\file.txt"));

  for (int count = 1; count <= 8; ++count)
  {
    QString mixed;
    mixed.reserve(count);
    for (int index = 0; index < count; ++index)
    {
      mixed += index % 2 == 0 ? QLatin1Char('/') : QLatin1Char('\\');
    }
    const auto result =
      dedup::parseWindowsAbsoluteLocator(mixed + QStringLiteral("server/share/file.txt"));
    if (count == 2)
    {
      QVERIFY(result);
      QCOMPARE(result->lexical(), QStringLiteral("//server/share/file.txt"));
    }
    else
    {
      QVERIFY(!result);
      QCOMPARE(
        result.error().code,
        count == 1 ? ErrorCode::RootedWithoutDrive : ErrorCode::ExcessLeadingSeparators);
    }
  }

  // Exact malformed leading-separator corpus captured from the Stage 0 crash.
  expectRejected(QStringLiteral("//////"), ErrorCode::ExcessLeadingSeparators);
}

void WindowsLocatorTests::rejectsRawUtf16Hazards()
{
  expectRejected(
    withEmbeddedCodeUnit(QStringLiteral("C:\\safe"), 0x0000, QStringLiteral("name")),
    ErrorCode::EmbeddedNull);
  expectRejected(
    withEmbeddedCodeUnit(QStringLiteral("C:\\safe"), 0x0001, QStringLiteral("name")),
    ErrorCode::ControlCharacter);
  expectRejected(
    withEmbeddedCodeUnit(QStringLiteral("C:\\safe"), 0x007f, QStringLiteral("name")),
    ErrorCode::ControlCharacter);
  expectRejected(
    withEmbeddedCodeUnit(QStringLiteral("C:\\safe"), 0x0085, QStringLiteral("name")),
    ErrorCode::ControlCharacter);
  expectRejected(
    withEmbeddedCodeUnit(QStringLiteral("C:\\safe"), 0x009f, QStringLiteral("name")),
    ErrorCode::ControlCharacter);
  expectRejected(
    withEmbeddedCodeUnit(QStringLiteral("C:\\safe"), 0xd800, QStringLiteral("name")),
    ErrorCode::UnpairedSurrogate);
  expectRejected(
    withEmbeddedCodeUnit(QStringLiteral("C:\\safe"), 0xdc00, QStringLiteral("name")),
    ErrorCode::UnpairedSurrogate);

  QString validPair = QStringLiteral("C:\\emoji-");
  validPair += QChar(0xd83d);
  validPair += QChar(0xde00);
  validPair += QStringLiteral(".txt");
  QVERIFY(dedup::parseWindowsAbsoluteLocator(validPair));
}

void WindowsLocatorTests::literalComponentRejectsSeparatorsAndUtf16Hazards()
{
  const auto forwardSlash = dedup::validateWindowsPathComponent(QStringView(u"literal/child"));
  QVERIFY(!forwardSlash);
  QCOMPARE(forwardSlash.error().code, ErrorCode::InvalidCharacter);
  QCOMPARE(forwardSlash.error().offset, qsizetype{7});

  const auto backslash = dedup::validateWindowsPathComponent(QStringView(u"literal\\child"));
  QVERIFY(!backslash);
  QCOMPARE(backslash.error().code, ErrorCode::InvalidCharacter);
  QCOMPARE(backslash.error().offset, qsizetype{7});

  const QString control = withEmbeddedCodeUnit(QStringLiteral("literal"), 0x0001);
  const auto controlResult = dedup::validateWindowsPathComponent(QStringView(control));
  QVERIFY(!controlResult);
  QCOMPARE(controlResult.error().code, ErrorCode::ControlCharacter);
}

QTEST_MAIN(WindowsLocatorTests)

#include "WindowsLocatorTests.moc"
