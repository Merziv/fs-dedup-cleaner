#pragma once

#include <QtCore/QLoggingCategory>
#include <QtCore/QString>
#include <QtCore/QStringView>
#include <QtCore/QtGlobal>

QT_FORWARD_DECLARE_CLASS(QJsonObject)

namespace dedup::diagnostics {

Q_DECLARE_LOGGING_CATEGORY(startup)
Q_DECLARE_LOGGING_CATEGORY(database)
Q_DECLARE_LOGGING_CATEGORY(scan)
Q_DECLARE_LOGGING_CATEGORY(scheduler)
Q_DECLARE_LOGGING_CATEGORY(trash)
Q_DECLARE_LOGGING_CATEGORY(thumbnail)

// 24 x 5 MiB keeps about five hours of a scan logging ~400 KB/min; 5 kept only ~1 h.
inline constexpr int LogFileCount = 24;
inline constexpr qint64 MaxLogFileBytes = 5LL * 1024LL * 1024LL;

struct Options
{
  // Empty uses AppLocalDataLocation/logs. Network and URL paths are rejected.
  QString directory;
  bool redactPaths = true;
};

// Installs a process-wide Qt message handler that writes local JSON Lines records. Calling it again
// with the same options is harmless.
[[nodiscard]] bool initialize(const Options& options = {}, QString* errorMessage = nullptr);
void shutdown();

[[nodiscard]] bool isInitialized();
[[nodiscard]] QString logDirectory();
[[nodiscard]] QString activeLogFilePath();

// The operation context is thread-local. When work moves to another thread, pass
// currentOperationId() along and create a matching OperationScope there.
[[nodiscard]] QString createOperationId(QStringView prefix = {});
[[nodiscard]] QString currentOperationId();
void setCurrentOperationId(QString operationId);
void clearCurrentOperationId();

class OperationScope final
{
public:
  explicit OperationScope(const QString& operationId);
  ~OperationScope();

  OperationScope(const OperationScope&) = delete;
  OperationScope& operator=(const OperationScope&) = delete;
  OperationScope(OperationScope&&) = delete;
  OperationScope& operator=(OperationScope&&) = delete;

private:
  QString m_previousOperationId;
};

// Use pathForLog() for path fields. The message handler also masks absolute paths it recognizes.
[[nodiscard]] QString pathForLog(QStringView path);
[[nodiscard]] QString sanitizeMessage(QStringView message);

// 8 x 1 MiB holds several thousand finished-scan records.
inline constexpr int ScanHistoryFileCount = 8;
inline constexpr qint64 MaxScanHistoryFileBytes = 1LL * 1024LL * 1024LL;
// One line per finished scan in <log directory>/scan-history.jsonl, rotated across up to
// ScanHistoryFileCount files. Outlives the diagnostics.jsonl rotation. Strings are redacted per
// field before encoding, so every line stays valid JSON.
void appendScanHistory(const QJsonObject& record);

}  // namespace dedup::diagnostics
