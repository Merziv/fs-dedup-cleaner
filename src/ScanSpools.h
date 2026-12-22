#pragma once

// Private on-disk spools and schedule indexes used by a scan: candidate
// eligibility spools, cleanup/deduplicate schedule indexes, the physical
// identity set, and stale-spool scavenging.

#include "FileIdentity.h"
#include "OperationHandleBudget.h"
#include "ScanCandidate.h"

#include <QtCore/QByteArray>
#include <QtCore/QDataStream>
#include <QtCore/QFile>
#include <QtCore/QHash>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryFile>
#include <QtCore/QVector>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlQuery>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#ifdef Q_OS_WIN
#include <qt_windows.h>

#include <winternl.h>
#endif

namespace scan_internal {

#ifdef Q_OS_WIN

enum class ScanSpoolDirectoryOpenMode : std::uint8_t
{
  ShareDelete,
  RetainNamespaceLease,
};

class ValidatedScanSpoolDirectory final
{
public:
  ValidatedScanSpoolDirectory() = default;

  ~ValidatedScanSpoolDirectory();

  ValidatedScanSpoolDirectory(const ValidatedScanSpoolDirectory&) = delete;
  ValidatedScanSpoolDirectory& operator=(const ValidatedScanSpoolDirectory&) = delete;
  ValidatedScanSpoolDirectory(ValidatedScanSpoolDirectory&&) = delete;
  ValidatedScanSpoolDirectory& operator=(ValidatedScanSpoolDirectory&&) = delete;

  [[nodiscard]] bool open(
    QString* errorMessage = nullptr,
    const ScanSpoolDirectoryOpenMode mode = ScanSpoolDirectoryOpenMode::ShareDelete);

  void reset() noexcept;

  [[nodiscard]] HANDLE handle() const noexcept;

  [[nodiscard]] const QString& path() const noexcept;

  [[nodiscard]] ULONG objectAttributes() const noexcept;

  [[nodiscard]] ULONGLONG volumeSerial() const noexcept;

  [[nodiscard]] qsizetype handleCount() const noexcept;

private:
  HANDLE m_handle = INVALID_HANDLE_VALUE;
  dedup::InspectedFile m_lease;
  QString m_path;
  ULONG m_objectAttributes = 0U;
  FILE_ID_INFO m_identity{};
};

struct RelativeScanSpoolOpenResult final
{
  HANDLE handle = INVALID_HANDLE_VALUE;
  DWORD error = ERROR_SUCCESS;
};

struct ReleasedPrivateScanSpoolHandle final
{
  HANDLE handle = INVALID_HANDLE_VALUE;
  dedup::OperationHandleBudget::Lease reservation;
};

class PrivateScanSpoolHandle final
{
public:
  PrivateScanSpoolHandle() = default;

  ~PrivateScanSpoolHandle();

  PrivateScanSpoolHandle(const PrivateScanSpoolHandle&) = delete;
  PrivateScanSpoolHandle& operator=(const PrivateScanSpoolHandle&) = delete;
  PrivateScanSpoolHandle(PrivateScanSpoolHandle&&) = delete;
  PrivateScanSpoolHandle& operator=(PrivateScanSpoolHandle&&) = delete;

  [[nodiscard]] bool create(
    const QLatin1StringView prefix,
    const QLatin1StringView suffix,
    const DWORD desiredAccess,
    const DWORD shareMode,
    const DWORD fileFlags,
    const qsizetype externalHandlesAfterCreate,
    const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
    const std::atomic_bool* cancellationToken,
    QString* errorMessage,
    const std::function<void()>& afterNamespaceLeaseForTesting = {},
    const std::function<void(qsizetype)>& observeNamespaceHandlesForTesting = {});

  [[nodiscard]] ReleasedPrivateScanSpoolHandle release() noexcept;

  [[nodiscard]] QString fileName() const;

  void reset() noexcept;

private:
  static void setError(QString* target, QString message);

  HANDLE m_handle = INVALID_HANDLE_VALUE;
  ValidatedScanSpoolDirectory m_directory;
  dedup::OperationHandleBudget::Lease m_namespaceHandleReservation;
  QString m_path;
  QString m_leafName;
  FILE_ID_INFO m_identity{};
  bool m_identityValid = false;
};
#endif

void scavengeStaleScanSpools(
  const std::function<bool()>& cancellationRequested,
  const std::function<void()>& beforeEntryForTesting);

enum class EligibilitySpoolReadResult : std::uint8_t
{
  Candidate,
  End,
  Error,
};

// Discovery can outpace hashing by millions of files. Keep only a bounded
// producer queue in memory and persist eligible records to an auto-removed
// temporary file. Content handles are opened only after the traversal threads
// have joined and released all cursor leases.
class EligibilitySpool final
{
public:
  explicit EligibilitySpool(
    const qint64 maximumSegmentBytes = kDefaultMaximumSegmentBytes,
    const bool independentlyReadableRecords = false,
    const qint64 maximumTotalBytes = kDefaultMaximumTotalBytes,
    std::function<void()> observeFlushForTesting = {})
    : m_maximumSegmentBytes(
        maximumSegmentBytes > 0 ? maximumSegmentBytes : kDefaultMaximumSegmentBytes)
    , m_maximumTotalBytes(maximumTotalBytes > 0 ? maximumTotalBytes : kDefaultMaximumTotalBytes)
    , m_independentlyReadableRecords(independentlyReadableRecords)
    , m_observeFlushForTesting(std::move(observeFlushForTesting))
  {}

  ~EligibilitySpool();

  [[nodiscard]] bool open(
    const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
    const std::atomic_bool* cancellationToken,
    QString* errorMessage,
    const std::function<void()>& afterNamespaceLeaseForTesting = {},
    const std::function<void(qsizetype)>& observeNamespaceHandlesForTesting = {});

  [[nodiscard]] bool append(
    const DiscoveredCandidate& candidate, QString* errorMessage, qint64* recordOffset = nullptr);

  [[nodiscard]] bool rewind(QString* errorMessage);

  [[nodiscard]] EligibilitySpoolReadResult
    readNext(DiscoveredCandidate* candidate, QString* errorMessage, qint64* recordOffset = nullptr);

  [[nodiscard]] EligibilitySpoolReadResult
    readAtOffset(const qint64 recordOffset, DiscoveredCandidate* candidate, QString* errorMessage);

  [[nodiscard]] qint64 recordCount() const noexcept;

  [[nodiscard]] qint64 bytesWritten() const noexcept;

  [[nodiscard]] qint64 segmentCount() const noexcept;

  [[nodiscard]] QString fileName() const;

private:
  [[nodiscard]] bool flushPendingWrites(QString* errorMessage);

  // Private delete-on-close spools never survive into another executable.
  static constexpr quint16 kRecordVersion = 1U;
  static constexpr qsizetype kMaxRecordBytes = qsizetype{1024} * 1024;
  static constexpr qint64 kDefaultMaximumSegmentBytes = 512LL * 1024LL * 1024LL;
  static constexpr qint64 kDefaultMaximumTotalBytes = 8LL * 1024LL * 1024LL * 1024LL;

  static void configure(QDataStream& stream);

  static void writeIdentityKey(QDataStream& stream, const dedup::PhysicalFileIdentity& identity);

  static bool readIdentityKey(QDataStream& stream, dedup::PhysicalFileIdentity* identity);

  static void setError(QString* target, QString message);

  dedup::OperationHandleBudget::Lease m_fileHandleReservation;
  QFile m_file;
  QString m_filePath;
  qint64 m_bytesWritten = 0;
  qint64 m_segmentBytesWritten = 0;
  qint64 m_recordCount = 0;
  qint64 m_segmentCount = 0;
  qint64 m_maximumSegmentBytes = kDefaultMaximumSegmentBytes;
  qint64 m_maximumTotalBytes = kDefaultMaximumTotalBytes;
  bool m_independentlyReadableRecords = false;
  bool m_writeDirty = false;
  std::function<void()> m_observeFlushForTesting;
  QHash<qint32, QString> m_writtenPreviousPaths;
  QHash<qint32, QString> m_readPreviousPaths;
};

enum class PhysicalIdentityInsertResult : std::uint8_t
{
  Inserted,
  AlreadyPresent,
  Error,
};

struct CleanupScheduleEntry
{
  qint64 sequence = -1;
  qint64 spoolOffset = -1;
  qint64 sizeBytes = 0;
  int deviceSlot = -1;
  int mediaType = 0;
  qint64 cohortCount = 1;
};

struct CleanupCohort final
{
  int mediaType = 0;
  qint64 sizeBytes = 0;
  qint64 candidateCount = 0;
  qint64 firstSequence = -1;
  qint64 priorityBase = -1;
  std::size_t deviceFactsBegin = 0;
  std::size_t deviceFactsCount = 0;
};

struct CleanupCohortDeviceFact final
{
  int deviceSlot = -1;
  qint64 candidateCount = 0;
  qint64 emittedCount = 0;
};

// Cleanup ordering is intentionally separate from the locator-bearing eligibility spool. This
// bounded private SQLite index contains numeric scheduling facts only, so it cannot disclose raw
// locations if a crash leaves a locked file behind. Immutable rows keep Deduplicate order in
// sequence and discovery age in spool_offset; the materialized relation uses sequence only as its
// priority ordinal. Cohort counts and scores are always derived transiently.
class CleanupScheduleIndex final
{
public:
  explicit CleanupScheduleIndex(
    std::function<void()> afterNamespaceLeaseForTesting = {},
    std::function<void()> beforeDatabaseOpenForTesting = {});

  ~CleanupScheduleIndex();

  CleanupScheduleIndex(const CleanupScheduleIndex&) = delete;
  CleanupScheduleIndex& operator=(const CleanupScheduleIndex&) = delete;

  [[nodiscard]] bool open(
    const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
    const std::atomic_bool* cancellationToken,
    QString* errorMessage,
    const std::function<void(qsizetype)>& observeNamespaceHandlesForTesting = {});

  [[nodiscard]] bool appendCompleted(
    const qint64 sequence,
    const qint64 spoolOffset,
    const int deviceSlot,
    const dedup::MediaType mediaType,
    const qint64 sizeBytes,
    const bool canonicalRankable,
    QString* errorMessage);

  [[nodiscard]] bool checkpoint(QString* errorMessage);

  [[nodiscard]] bool appendSyntheticRowsForTesting(
    const qint64 uniqueCohortRows,
    const QVector<qint64>& sameCohortRowsByDevice,
    QString* errorMessage);

  [[nodiscard]] bool seal(
    const std::function<bool()>& cancellationRequested,
    const std::function<void(qint64)>& beforeCohortRebuildBatch,
    const std::function<void(qint64)>& beforeMaterializationBatch,
    QString* errorMessage);

  [[nodiscard]] bool takeNextBatch(
    QVector<CleanupScheduleEntry>* entries,
    const std::function<bool()>& cancellationRequested,
    const std::function<void(qint64)>& observeAgingRowsInspected,
    QString* errorMessage);

  [[nodiscard]] bool
    validateForReplay(const std::function<bool()>& cancellationRequested, QString* errorMessage);

  [[nodiscard]] QString databasePath() const;

  [[nodiscard]] bool capacityLimitExceeded() const noexcept;

  [[nodiscard]] qint64 effectiveMaxPageCount() const noexcept;

  void setMaxPageCountForTesting(qint64 maxPageCount) noexcept;

  void setMaxTransientEntriesForTesting(std::size_t maxEntries) noexcept;

private:
  [[nodiscard]] static CleanupScheduleEntry entryFromQuery(const QSqlQuery& query);

  [[nodiscard]] static qint64
    priorityScore(const qint64 sizeBytes, const qint64 candidateCount) noexcept;

  [[nodiscard]] static bool
    cohortPrecedes(const CleanupCohort& candidate, const CleanupCohort& reference) noexcept;

  [[nodiscard]] CleanupCohort* findCohort(const int mediaType, const qint64 sizeBytes);

  [[nodiscard]] const CleanupCohort* findCohort(const int mediaType, const qint64 sizeBytes) const;

  [[nodiscard]] qint64 cohortCountFor(const int mediaType, const qint64 sizeBytes) const;

  [[nodiscard]] bool isTrulyLowerPriority(
    const CleanupScheduleEntry& candidate, const CleanupScheduleEntry& reference) const;

  [[nodiscard]] bool transientMetadataWithinBound(
    const std::size_t cohortCount, const std::size_t deviceFactCount) const noexcept;

  [[nodiscard]] bool
    removeEntries(const QVector<CleanupScheduleEntry>& entries, QString* errorMessage);

  static void setError(QString* target, QString message);

  std::function<void()> m_afterNamespaceLeaseForTesting;
  std::function<void()> m_beforeDatabaseOpenForTesting;
#ifdef Q_OS_WIN
  PrivateScanSpoolHandle m_fileGuard;
#else
  QTemporaryFile m_file;
#endif
  QString m_databasePath;
  QString m_connectionName;
  QSqlDatabase m_database;
  QSqlQuery m_insertRankable;
  QSqlQuery m_insertDeferred;
  QSqlQuery m_takePriority;
  QSqlQuery m_takeAgingSpoolBatch;
  QSqlQuery m_takeDeferred;
  QSqlQuery m_removePriority;
  std::vector<CleanupCohort> m_cohortsByKey;
  std::vector<CleanupCohortDeviceFact> m_cohortDeviceFacts;
  qint64 m_completedRowCount = 0;
  qint64 m_rankableRowCount = 0;
  qint64 m_deferredRowCount = 0;
  qint64 m_remainingPriorityRows = 0;
  qint64 m_remainingDeferredRows = 0;
  qint64 m_agingSpoolCursor = -1;
  qint64 m_deferredSequenceCursor = -1;
  qint64 m_agingRowsInspected = 0;
  static constexpr qint64 kTransactionRowInterval = 256;
  static constexpr qint64 kSyntheticTransactionRowInterval = 8'192;
  static constexpr qint64 kMaximumSyntheticRows = 1'000'000;
  static constexpr qint64 kSyntheticUniqueSizeBase = 1'000'000'000;
  static constexpr qint64 kSyntheticSameCohortSize = 7'777'777;
  static constexpr qint64 kMaterializationWorkInterval = 256;
  static constexpr qint64 kAgingSequenceBatchSize = 256;
  static constexpr qsizetype kValidationBatchSize = 256;
  static constexpr qsizetype kPriorityDispatchCount = 31;
  static constexpr qint64 kDefaultMaxPageCount = 1'048'576;
  static constexpr std::size_t kMaximumTransientEntries = 1'050'000;
  static constexpr std::size_t kMaximumTransientMetadataBytes = std::size_t{128} * 1024U * 1024U;
  qint64 m_maxPageCount = kDefaultMaxPageCount;
  qint64 m_effectiveMaxPageCount = -1;
  std::size_t m_maxTransientEntries = kMaximumTransientEntries;
  bool m_capacityLimitExceeded = false;
  bool m_sealed = false;
};

struct DeduplicateScheduleEntry final
{
  qint64 sequence = -1;
  qint64 spoolOffset = -1;
  int sourceScopeIndex = -1;
  int deviceSlot = -1;
};

// Deduplicate mode keeps the compact locator spool prefix-compressed. A second
// private fixed-width file stores one 64-bit spool offset per candidate,
// partitioned into pre-sized scope sections. That permits device/sibling-scope
// round-robin replay without putting paths in memory or introducing SQLite on
// the default path. Cleanup's mode-equivalence pass additionally stores the
// numeric discovery sequence; Deduplicate retains its fixed-width offset and
// validation-flag records.
class DeduplicateScheduleIndex final
{
public:
  enum class BatchState : quint8
  {
    Ready,
    Exhausted,
    WaitingForCredit,
  };

  DeduplicateScheduleIndex(
    const QVector<qint64>& countsByScope,
    QVector<int> deviceSlotsByScope,
    const bool includeSequence = false);

  [[nodiscard]] bool open(
    const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
    const std::atomic_bool* cancellationToken,
    QString* errorMessage,
    const std::function<void()>& afterNamespaceLeaseForTesting = {},
    const std::function<void(qsizetype)>& observeNamespaceHandlesForTesting = {});

  [[nodiscard]] bool append(
    const int sourceScopeIndex,
    const qint64 spoolOffset,
    const qint64 sequence,
    QString* errorMessage,
    const bool requiresValidation = true);

  [[nodiscard]] bool seal(const std::function<bool()>& cancellationRequested, QString* errorMessage);

  [[nodiscard]] bool takeNextBatch(
    const qsizetype maximumEntries,
    QVector<DeduplicateScheduleEntry>* entries,
    QString* errorMessage,
    const QVector<qsizetype>* deviceEntryLimits = nullptr,
    BatchState* state = nullptr);

  [[nodiscard]] bool hasRemainingEntriesForDevice(const qsizetype device) const noexcept;

  // The replay order is also used as the deterministic physical-alias
  // canonicalization order.  Schedule construction can happen before all
  // validation futures have settled, so callers need a way to inspect that
  // immutable order and then perform the normal replay from its beginning.
  void rewind() noexcept;

  [[nodiscard]] QString fileName() const;

private:
  [[nodiscard]] qint64 recordBytes() const noexcept;

  struct Section final
  {
    qint64 baseRecord = 0;
    qint64 count = 0;
    qint64 written = 0;
    qint64 read = 0;
  };

  static void setError(QString* target, const QString& message);

  static constexpr qint64 kMaximumBytes = 8LL * 1024LL * 1024LL * 1024LL;
  static constexpr qint64 kFlushRecordInterval = 16'384;
  dedup::OperationHandleBudget::Lease m_fileHandleReservation;
#ifdef Q_OS_WIN
  QFile m_file;
  QString m_filePath;
#else
  QTemporaryFile m_file;
#endif
  bool m_includeSequence = false;
  QVector<Section> m_sections;
  QVector<int> m_deviceSlotsByScope;
  QVector<QVector<int>> m_scopesByDevice;
  QVector<qsizetype> m_nextScopeByDevice;
  qint64 m_totalRecords = 0;
  qint64 m_remainingRecords = 0;
  qint64 m_recordsSinceFlush = 0;
  bool m_sealed = false;
};

QByteArray binaryPhysicalIdentityKey(const dedup::PhysicalFileIdentity& identity);

class PhysicalIdentitySpoolSet final
{
public:
  explicit PhysicalIdentitySpoolSet(
    const qint64 maximumRows,
    std::function<void()> afterNamespaceLeaseForTesting = {},
    std::function<void()> beforeDatabaseOpenForTesting = {});

  ~PhysicalIdentitySpoolSet();

  PhysicalIdentitySpoolSet(const PhysicalIdentitySpoolSet&) = delete;
  PhysicalIdentitySpoolSet& operator=(const PhysicalIdentitySpoolSet&) = delete;
  PhysicalIdentitySpoolSet(PhysicalIdentitySpoolSet&&) = delete;
  PhysicalIdentitySpoolSet& operator=(PhysicalIdentitySpoolSet&&) = delete;

  [[nodiscard]] bool open(
    const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
    const std::atomic_bool* cancellationToken,
    QString* errorMessage,
    const std::function<void(qsizetype)>& observeNamespaceHandlesForTesting = {});

  [[nodiscard]] PhysicalIdentityInsertResult
    insert(const dedup::PhysicalFileIdentity& identity, QString* errorMessage);

  [[nodiscard]] bool canonicalSequence(
    const dedup::PhysicalFileIdentity& identity,
    const qint64 candidateSequence,
    qint64* canonicalSequence,
    QString* errorMessage);

  [[nodiscard]] qint64 rowCount() const noexcept;

  [[nodiscard]] qint64 databaseBytes() const;

  [[nodiscard]] QString databasePath() const;

  [[nodiscard]] qint64 effectivePageSize() const noexcept;

  [[nodiscard]] qint64 effectiveMaxPageCount() const noexcept;

private:
  static constexpr qint64 kMaximumRows = 64'000'000;
  static constexpr qint64 kMaximumDatabaseBytes = 4LL * 1024LL * 1024LL * 1024LL;
  static constexpr qint64 kPageSize = 4096LL;
  static constexpr qint64 kMaximumPageCount = kMaximumDatabaseBytes / kPageSize;

  static void setError(QString* target, QString message);

  std::function<void()> m_afterNamespaceLeaseForTesting;
  std::function<void()> m_beforeDatabaseOpenForTesting;
#ifdef Q_OS_WIN
  PrivateScanSpoolHandle m_fileGuard;
#else
  QTemporaryFile m_file;
#endif
  QString m_databasePath;
  QString m_connectionName;
  QSqlDatabase m_database;
  QSqlQuery m_insertQuery;
  QSqlQuery m_containsQuery;
  QSqlQuery m_setCanonicalQuery;
  QSqlQuery m_getCanonicalQuery;
  qint64 m_maximumRows = 0;
  qint64 m_rowCount = 0;
  qint64 m_effectivePageSize = -1;
  qint64 m_effectiveMaxPageCount = -1;
};

}  // namespace scan_internal
