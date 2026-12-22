#include "Diagnostics.h"

#include "AppDataPaths.h"

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QIODevice>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QMutex>
#include <QtCore/QMutexLocker>
#include <QtCore/QRegularExpression>
#include <QtCore/QStandardPaths>
#include <QtCore/QThread>
#include <QtCore/QUuid>
#include <QtCore/QtLogging>
#include <atomic>
#include <cstdio>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace dedup::diagnostics {

Q_LOGGING_CATEGORY(startup, "fsdedup.startup")
Q_LOGGING_CATEGORY(database, "fsdedup.database")
Q_LOGGING_CATEGORY(scan, "fsdedup.scan")
Q_LOGGING_CATEGORY(scheduler, "fsdedup.scheduler")
Q_LOGGING_CATEGORY(trash, "fsdedup.trash")
Q_LOGGING_CATEGORY(thumbnail, "fsdedup.thumbnail")

namespace {

constexpr qsizetype MaxMessageCharacters = 64 * 1024;
constexpr auto LogFileName = "diagnostics.jsonl";

struct DiagnosticsState
{
  QMutex mutex;
  QFile file;
  qint64 activeFileBytes = 0;
  QString directory;
  QByteArray redactionSalt = QUuid::createUuid().toRfc4122();
  QtMessageHandler previousHandler = nullptr;
  std::atomic_bool redactPaths{true};
  bool initialized = false;
};

DiagnosticsState& state()
{
  // The message handler can outlive ordinary static objects during process
  // teardown, so deliberately retain this small process-lifetime state.
  static DiagnosticsState* const instance = new DiagnosticsState;
  return *instance;
}

thread_local QString operationId;
thread_local bool handlingMessage = false;

QString activePath(const DiagnosticsState& diagnosticsState)
{
  return QDir(diagnosticsState.directory).filePath(QString::fromLatin1(LogFileName));
}

QString archivePath(const DiagnosticsState& diagnosticsState, int index)
{
  return activePath(diagnosticsState) + QStringLiteral(".%1").arg(index);
}

bool openActiveFileLocked(DiagnosticsState& diagnosticsState)
{
  diagnosticsState.file.setFileName(activePath(diagnosticsState));
  if (!diagnosticsState.file.open(
        QIODevice::WriteOnly | QIODevice::Append | QIODevice::Unbuffered))
  {
    diagnosticsState.activeFileBytes = 0;
    return false;
  }
  diagnosticsState.activeFileBytes = diagnosticsState.file.size();
  return true;
}

bool rotateLocked(DiagnosticsState& diagnosticsState)
{
  if (diagnosticsState.file.isOpen())
  {
    diagnosticsState.file.flush();
    diagnosticsState.file.close();
  }

  for (int index = LogFileCount - 1; index >= 1; --index)
  {
    const QString destination = archivePath(diagnosticsState, index);
    const QString source =
      index == 1 ? activePath(diagnosticsState) : archivePath(diagnosticsState, index - 1);

    if (QFile::exists(destination) && !QFile::remove(destination))
    {
      openActiveFileLocked(diagnosticsState);
      return false;
    }
    if (QFile::exists(source) && !QFile::rename(source, destination))
    {
      openActiveFileLocked(diagnosticsState);
      return false;
    }
  }

  return openActiveFileLocked(diagnosticsState);
}

QString messageTypeName(QtMsgType type)
{
  switch (type)
  {
    case QtDebugMsg:
      return QStringLiteral("debug");
    case QtInfoMsg:
      return QStringLiteral("info");
    case QtWarningMsg:
      return QStringLiteral("warning");
    case QtCriticalMsg:
      return QStringLiteral("critical");
    case QtFatalMsg:
      return QStringLiteral("fatal");
  }
  return QStringLiteral("unknown");
}

const QRegularExpression& quotedPathPattern()
{
  static const auto* const pattern = new QRegularExpression(
    QString::fromLatin1(
      R"regex((["'])(?:(?:file:///)?[A-Za-z]:[\\/]|\\\\|(?<!:)//|/|~[\\/])[^"'\r\n]*\1)regex"),
    QRegularExpression::CaseInsensitiveOption);
  return *pattern;
}

const QRegularExpression& drivePathPattern()
{
  static const auto* const pattern = new QRegularExpression(
    QString::fromLatin1(R"regex((?<![A-Za-z0-9_])(?:file:///)?[A-Za-z]:[\\/][^"\r\n,;|]*)regex"),
    QRegularExpression::CaseInsensitiveOption);
  return *pattern;
}

const QRegularExpression& uncPathPattern()
{
  static const auto* const pattern = new QRegularExpression(
    QString::fromLatin1(R"regex((?<![:A-Za-z0-9_])(?:\\\\|//)[^"\r\n,;|]*)regex"));
  return *pattern;
}

const QRegularExpression& unixPathPattern()
{
  static const auto* const pattern = new QRegularExpression(
    QString::fromLatin1(R"regex((?<![A-Za-z0-9_:])(?:~[\\/]|/)(?!/)[^"\r\n,;|]*)regex"));
  return *pattern;
}

QString sanitizeMessageInternal(QStringView message, bool redactPaths)
{
  QString sanitized = message.toString();
  if (!redactPaths || sanitized.isEmpty())
  {
    return sanitized;
  }

  constexpr auto redacted = "<path:redacted>";
  const QString replacement = QString::fromLatin1(redacted);
  sanitized.replace(quotedPathPattern(), replacement);
  sanitized.replace(drivePathPattern(), replacement);
  sanitized.replace(uncPathPattern(), replacement);
  sanitized.replace(unixPathPattern(), replacement);
  return sanitized;
}

QJsonObject sanitizeJsonObject(const QJsonObject& object, bool redactPaths);
QJsonArray sanitizeJsonArray(const QJsonArray& array, bool redactPaths);

QJsonValue sanitizeJsonValue(const QJsonValue& value, bool redactPaths)
{
  if (!redactPaths)
  {
    return value;
  }
  if (value.isString())
  {
    return sanitizeMessageInternal(value.toString(), true);
  }
  if (value.isObject())
  {
    return sanitizeJsonObject(value.toObject(), true);
  }
  if (value.isArray())
  {
    return sanitizeJsonArray(value.toArray(), true);
  }
  return value;
}

QJsonObject sanitizeJsonObject(const QJsonObject& object, bool redactPaths)
{
  if (!redactPaths)
  {
    return object;
  }
  QJsonObject sanitized;
  for (auto it = object.constBegin(); it != object.constEnd(); ++it)
  {
    sanitized.insert(
      sanitizeMessageInternal(it.key(), true), sanitizeJsonValue(it.value(), true));
  }
  return sanitized;
}

QJsonArray sanitizeJsonArray(const QJsonArray& array, bool redactPaths)
{
  if (!redactPaths)
  {
    return array;
  }
  QJsonArray sanitized;
  for (const QJsonValue& element : array)
  {
    sanitized.append(sanitizeJsonValue(element, true));
  }
  return sanitized;
}

bool rotateScanHistoryFile(const QString& path)
{
  const auto archiveFor = [&path](int index) {
    return path + QStringLiteral(".%1").arg(index);
  };
  for (int index = ScanHistoryFileCount - 1; index >= 1; --index)
  {
    const QString destination = archiveFor(index);
    const QString source = index == 1 ? path : archiveFor(index - 1);
    if (QFile::exists(destination) && !QFile::remove(destination))
    {
      return false;
    }
    if (QFile::exists(source) && !QFile::rename(source, destination))
    {
      return false;
    }
  }
  return true;
}

QString pathTokenLocked(QStringView path, const DiagnosticsState& diagnosticsState)
{
  QByteArray input = diagnosticsState.redactionSalt;
  input.append(QDir::cleanPath(QDir::fromNativeSeparators(path.toString())).toUtf8());
  const QByteArray digest =
    QCryptographicHash::hash(input, QCryptographicHash::Sha256).toHex().left(16);
  return QStringLiteral("<path:%1>").arg(QString::fromLatin1(digest));
}

QString normalizeOperationId(QStringView value)
{
  QString normalized;
  normalized.reserve(qMin<qsizetype>(value.size(), 96));

  for (const QChar character : value.left(96))
  {
    const ushort code = character.unicode();
    const bool asciiLetter = (code >= 'A' && code <= 'Z') || (code >= 'a' && code <= 'z');
    const bool asciiDigit = code >= '0' && code <= '9';
    if (asciiLetter || asciiDigit || code == '_' || code == '-')
    {
      normalized.append(character);
    }
    else if (!normalized.isEmpty() && !normalized.endsWith(QLatin1Char('-')))
    {
      normalized.append(QLatin1Char('-'));
    }
  }

  while (normalized.startsWith(QLatin1Char('-')))
  {
    normalized.remove(0, 1);
  }
  while (normalized.endsWith(QLatin1Char('-')))
  {
    normalized.chop(1);
  }
  return normalized;
}

QString threadIdString()
{
  const auto value = reinterpret_cast<quintptr>(QThread::currentThreadId());
  return QString::number(static_cast<qulonglong>(value), 16);
}

QByteArray makeRecordLocked(
  QtMsgType type,
  const QMessageLogContext& context,
  const QString& sanitizedMessage,
  bool messageTruncated,
  const DiagnosticsState& diagnosticsState)
{
  QJsonObject record;
  record.insert(
    QStringLiteral("timestamp_utc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
  record.insert(QStringLiteral("level"), messageTypeName(type));
  record.insert(
    QStringLiteral("category"),
    QString::fromUtf8(context.category != nullptr ? context.category : "default"));
  record.insert(QStringLiteral("thread_id"), threadIdString());
  record.insert(QStringLiteral("message"), sanitizedMessage);

  if (!operationId.isEmpty())
  {
    record.insert(QStringLiteral("operation_id"), operationId);
  }
  if (messageTruncated)
  {
    record.insert(QStringLiteral("message_truncated"), true);
  }
  if (context.file != nullptr)
  {
    const QString sourceFile = QString::fromUtf8(context.file);
    record.insert(
      QStringLiteral("source_file"),
      diagnosticsState.redactPaths.load(std::memory_order_relaxed)
        ? pathTokenLocked(sourceFile, diagnosticsState)
        : sourceFile);
  }
  if (context.line > 0)
  {
    record.insert(QStringLiteral("source_line"), context.line);
  }
  if (context.function != nullptr)
  {
    record.insert(
      QStringLiteral("source_function"),
      sanitizeMessageInternal(
        QString::fromUtf8(context.function),
        diagnosticsState.redactPaths.load(std::memory_order_relaxed)));
  }

  QByteArray encoded = QJsonDocument(record).toJson(QJsonDocument::Compact);
  encoded.append('\n');
  return encoded;
}

void writeRecordLocked(
  DiagnosticsState& diagnosticsState,
  QtMsgType type,
  const QMessageLogContext& context,
  const QString& sanitizedMessage)
{
  if (!diagnosticsState.file.isOpen())
  {
    return;
  }

  const bool truncated = sanitizedMessage.size() > MaxMessageCharacters;
  QString truncatedMessage;
  if (truncated)
  {
    truncatedMessage = sanitizedMessage.left(MaxMessageCharacters);
    truncatedMessage.append(QStringLiteral(" [truncated]"));
  }

  const QByteArray encoded = makeRecordLocked(
    type, context, truncated ? truncatedMessage : sanitizedMessage, truncated, diagnosticsState);
  const qint64 recordBytes = static_cast<qint64>(encoded.size());
  if (recordBytes > MaxLogFileBytes)
  {
    return;
  }

  const qint64 currentBytes = diagnosticsState.activeFileBytes;
  if (
    currentBytes > 0 && currentBytes + recordBytes > MaxLogFileBytes
    && !rotateLocked(diagnosticsState))
  {
    return;
  }

  const qint64 written = diagnosticsState.file.write(encoded);
  if (written > 0)
  {
    diagnosticsState.activeFileBytes += written;
  }
  if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg)
  {
    diagnosticsState.file.flush();
  }
}

void writeToStandardError(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
  QByteArray output = qFormatLogMessage(type, context, message).toLocal8Bit();
  std::fwrite(output.constData(), 1, static_cast<std::size_t>(output.size()), stderr);
  if (!output.endsWith('\n'))
  {
    std::fputc('\n', stderr);
  }
  std::fflush(stderr);
}

void diagnosticsMessageHandler(
  QtMsgType type, const QMessageLogContext& context, const QString& message)
{
  if (handlingMessage)
  {
    constexpr auto recursiveMessage = "Recursive Qt log suppressed by the diagnostics handler.\n";
    std::fputs(recursiveMessage, stderr);
    std::fflush(stderr);
    return;
  }

  handlingMessage = true;
  struct ResetHandlingFlag final
  {
    ~ResetHandlingFlag()
    {
      handlingMessage = false;
    }
  } resetHandlingFlag;

  DiagnosticsState& diagnosticsState = state();
  QtMessageHandler previousHandler = nullptr;
  bool redactPaths = diagnosticsState.redactPaths.load(std::memory_order_acquire);
  QString sanitizedMessage = sanitizeMessageInternal(message, redactPaths);
  {
    QMutexLocker locker(&diagnosticsState.mutex);
    previousHandler = diagnosticsState.previousHandler;
    const bool lockedRedactPaths = diagnosticsState.redactPaths.load(std::memory_order_relaxed);
    if (lockedRedactPaths != redactPaths)
    {
      redactPaths = lockedRedactPaths;
      sanitizedMessage = sanitizeMessageInternal(message, redactPaths);
    }
    if (diagnosticsState.initialized)
    {
      writeRecordLocked(diagnosticsState, type, context, sanitizedMessage);
    }
  }

  const char* forwardedFile = redactPaths && context.file != nullptr ? "<redacted>" : context.file;
  const QMessageLogContext forwardedContext(
    forwardedFile, context.line, context.function, context.category);
  if (previousHandler != nullptr && previousHandler != diagnosticsMessageHandler)
  {
    previousHandler(type, forwardedContext, sanitizedMessage);
  }
  else
  {
    writeToStandardError(type, forwardedContext, sanitizedMessage);
  }
}

void setError(QString* errorMessage, const QString& message)
{
  if (errorMessage != nullptr)
  {
    *errorMessage = message;
  }
}

bool sameDirectory(const QString& left, const QString& right)
{
#ifdef Q_OS_WIN
  return left.compare(right, Qt::CaseInsensitive) == 0;
#else
  return left == right;
#endif
}

bool isRemoteStoragePath(const QString& path)
{
#ifdef Q_OS_WIN
  const QString nativeRoot = QDir::toNativeSeparators(QDir(path).rootPath());
  if (nativeRoot.isEmpty())
  {
    return true;
  }
  return GetDriveTypeW(reinterpret_cast<LPCWSTR>(nativeRoot.utf16())) == DRIVE_REMOTE;
#else
  Q_UNUSED(path);
  return false;
#endif
}

}  // namespace

bool initialize(const Options& options, QString* errorMessage)
{
  if (errorMessage != nullptr)
  {
    errorMessage->clear();
  }

  QString requestedDirectory = options.directory.trimmed();
  if (requestedDirectory.isEmpty())
  {
    requestedDirectory =
      QDir(appDataLocation(QStandardPaths::AppLocalDataLocation))
        .filePath(QStringLiteral("logs"));
  }
  if (requestedDirectory.isEmpty())
  {
    setError(errorMessage, QStringLiteral("No writable local diagnostics directory is available."));
    return false;
  }

  const QString slashPath = QDir::fromNativeSeparators(requestedDirectory);
  if (slashPath.startsWith(QStringLiteral("//")) || slashPath.contains(QStringLiteral("://")))
  {
    setError(
      errorMessage, QStringLiteral("Network and URL diagnostics directories are not supported."));
    return false;
  }

  QString resolvedDirectory = QDir::cleanPath(slashPath);
  if (QDir::isRelativePath(resolvedDirectory))
  {
    resolvedDirectory = QDir::cleanPath(QDir::current().absoluteFilePath(resolvedDirectory));
  }
  if (isRemoteStoragePath(resolvedDirectory))
  {
    setError(
      errorMessage, QStringLiteral("Mapped network diagnostics directories are not supported."));
    return false;
  }

  DiagnosticsState& diagnosticsState = state();
  QMutexLocker locker(&diagnosticsState.mutex);
  if (diagnosticsState.initialized)
  {
    if (
      sameDirectory(diagnosticsState.directory, resolvedDirectory)
      && diagnosticsState.redactPaths.load(std::memory_order_relaxed) == options.redactPaths)
    {
      return true;
    }
    setError(
      errorMessage, QStringLiteral("Diagnostics are already initialized with different options."));
    return false;
  }

  if (!QDir().mkpath(resolvedDirectory))
  {
    setError(errorMessage, QStringLiteral("Failed to create the local diagnostics directory."));
    return false;
  }

  diagnosticsState.directory = resolvedDirectory;
  diagnosticsState.redactPaths.store(options.redactPaths, std::memory_order_release);
  if (!openActiveFileLocked(diagnosticsState))
  {
    diagnosticsState.directory.clear();
    diagnosticsState.redactPaths.store(true, std::memory_order_release);
    setError(errorMessage, QStringLiteral("Failed to open the local diagnostics log."));
    return false;
  }

  if (diagnosticsState.activeFileBytes >= MaxLogFileBytes && !rotateLocked(diagnosticsState))
  {
    diagnosticsState.file.close();
    diagnosticsState.activeFileBytes = 0;
    diagnosticsState.directory.clear();
    diagnosticsState.redactPaths.store(true, std::memory_order_release);
    setError(errorMessage, QStringLiteral("Failed to rotate the local diagnostics log."));
    return false;
  }

  diagnosticsState.initialized = true;
  diagnosticsState.previousHandler = qInstallMessageHandler(diagnosticsMessageHandler);
  if (diagnosticsState.previousHandler == diagnosticsMessageHandler)
  {
    diagnosticsState.previousHandler = nullptr;
  }
  return true;
}

void shutdown()
{
  DiagnosticsState& diagnosticsState = state();
  QMutexLocker locker(&diagnosticsState.mutex);
  if (!diagnosticsState.initialized)
  {
    return;
  }

  diagnosticsState.initialized = false;
  const QtMessageHandler displaced = qInstallMessageHandler(diagnosticsState.previousHandler);
  if (displaced != diagnosticsMessageHandler)
  {
    qInstallMessageHandler(displaced);
  }

  diagnosticsState.file.flush();
  diagnosticsState.file.close();
  diagnosticsState.activeFileBytes = 0;
  diagnosticsState.previousHandler = nullptr;
  diagnosticsState.directory.clear();
  diagnosticsState.redactPaths.store(true, std::memory_order_release);
}

bool isInitialized()
{
  DiagnosticsState& diagnosticsState = state();
  QMutexLocker locker(&diagnosticsState.mutex);
  return diagnosticsState.initialized;
}

QString logDirectory()
{
  DiagnosticsState& diagnosticsState = state();
  QMutexLocker locker(&diagnosticsState.mutex);
  return diagnosticsState.directory;
}

QString activeLogFilePath()
{
  DiagnosticsState& diagnosticsState = state();
  QMutexLocker locker(&diagnosticsState.mutex);
  return diagnosticsState.directory.isEmpty() ? QString() : activePath(diagnosticsState);
}

QString createOperationId(QStringView prefix)
{
  QString normalizedPrefix = normalizeOperationId(prefix);
  normalizedPrefix.truncate(24);
  const QString uniquePart = QUuid::createUuid().toString(QUuid::Id128);
  return normalizedPrefix.isEmpty() ? uniquePart : normalizedPrefix + QLatin1Char('-') + uniquePart;
}

QString currentOperationId()
{
  return operationId;
}

void setCurrentOperationId(QString value)
{
  operationId = normalizeOperationId(value);
}

void clearCurrentOperationId()
{
  operationId.clear();
}

OperationScope::OperationScope(const QString& value) : m_previousOperationId(operationId)
{
  setCurrentOperationId(value);
}

OperationScope::~OperationScope()
{
  operationId = m_previousOperationId;
}

QString pathForLog(QStringView path)
{
  DiagnosticsState& diagnosticsState = state();
  QMutexLocker locker(&diagnosticsState.mutex);
  return diagnosticsState.redactPaths.load(std::memory_order_relaxed)
           ? pathTokenLocked(path, diagnosticsState)
           : path.toString();
}

QString sanitizeMessage(QStringView message)
{
  DiagnosticsState& diagnosticsState = state();
  QMutexLocker locker(&diagnosticsState.mutex);
  return sanitizeMessageInternal(
    message, diagnosticsState.redactPaths.load(std::memory_order_relaxed));
}

void appendScanHistory(const QJsonObject& record)
{
  DiagnosticsState& diagnosticsState = state();
  QMutexLocker locker(&diagnosticsState.mutex);
  // No stray file when a test runs without diagnostics.
  if (!diagnosticsState.initialized)
  {
    return;
  }

  // Redact string fields (and keys, recursively) before JSON encoding so path-valued
  // fields never corrupt the JSON syntax of the line.
  QJsonObject stamped = sanitizeJsonObject(
    record, diagnosticsState.redactPaths.load(std::memory_order_relaxed));
  stamped.insert(
    QStringLiteral("timestamp_utc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs));
  QByteArray line = QJsonDocument(stamped).toJson(QJsonDocument::Compact);
  line.append('\n');
  if (line.size() > MaxScanHistoryFileBytes)
  {
    return;
  }

  const QString path =
    QDir(diagnosticsState.directory).filePath(QStringLiteral("scan-history.jsonl"));
  QFile file(path);
  if (file.size() + line.size() > MaxScanHistoryFileBytes && !rotateScanHistoryFile(path))
  {
    // Stay bounded: without the rotation this record is dropped.
    return;
  }
  if (file.open(QIODevice::WriteOnly | QIODevice::Append))
  {
    file.write(line);
  }
}

}  // namespace dedup::diagnostics
