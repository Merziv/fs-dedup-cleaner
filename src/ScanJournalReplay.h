#pragma once

// USN journal handling for scans: fence capture, candidate queue, page resolution and materialized
// replay, plus shared helpers for matching media and scope paths.

#include "DbWriteCoordinator.h"
#include "DurableScanState.h"
#include "OperationHandleBudget.h"
#include "ScanBoundedUsn.h"
#include "ScanCandidate.h"
#include "ScanWorker.h"
#include "ScopeAuthorization.h"
#include "UsnJournal.h"
#include "WorkScheduler.h"

#include <QtCore/QByteArray>
#include <QtCore/QMutex>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QStringView>
#include <QtCore/QVector>
#include <QtCore/QWaitCondition>
#include <QtSql/QSqlDatabase>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>

namespace scan_internal {

class ScopedSqlConnection
{
public:
  ScopedSqlConnection(QSqlDatabase& db, QString connectionName)
    : m_db(db), m_connectionName(std::move(connectionName))
  {}

  ~ScopedSqlConnection()
  {
    if (m_db.isOpen())
    {
      m_db.close();
    }
    m_db = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connectionName);
  }

private:
  QSqlDatabase& m_db;
  QString m_connectionName;
};

[[nodiscard]] bool classifyMediaExtension(
  QStringView extension, dedup::MediaMode mode, dedup::MediaType* outMediaType);
[[nodiscard]] QStringView extensionViewForPath(const QString& path);
[[nodiscard]] bool classifyMediaPath(
  const QString& path, dedup::MediaMode mode, dedup::MediaType* outMediaType);

[[nodiscard]] QString normalizedScopePrefix(const QString& scopePath);
[[nodiscard]] QStringList collapseCoveredScopes(const QStringList& scopes);
[[nodiscard]] bool lexicalPathUnderAnyScope(
  const QString& normalizedFilePath, const QStringList& normalizedScopePrefixes);
[[nodiscard]] bool pathUnderAnyScope(
  const QString& filePath, const QStringList& normalizedScopePrefixes);
[[nodiscard]] bool lexicalDirectoryUnderAnyScope(
  const QString& normalizedDirectoryPath, const QStringList& normalizedScopePrefixes);
[[nodiscard]] bool directoryUnderAnyScope(
  const QString& directoryPath, const QStringList& normalizedScopePrefixes);

struct ScanJournalBaseline
{
  QString volumeKey;
  QString representativeScope;
  qsizetype schedulerScopeIndex = -1;
  QByteArray durableVolumeKey;
  qint64 cursorUsn = 0;
  qint64 fenceUsn = 0;
  dedup::UsnJournalState state;
};

struct JournalPlanFenceCaptureResult
{
  bool ready = false;
  bool staleIdentity = false;
  QString error;
};

[[nodiscard]] JournalPlanFenceCaptureResult captureJournalPlanFences(
  const std::shared_ptr<DbWriteCoordinator>& writer,
  const std::shared_ptr<dedup::WorkScheduler>& scheduler,
  const std::shared_ptr<dedup::OperationHandleBudget>& handleBudget,
  qint64 sessionId,
  const dedup::DiscoveryCandidatePlanIdentity& identity,
  const QVector<ScanJournalBaseline>& baselines,
  BoundedUsnOptions nativeOptions,
  const std::function<bool()>& cancelled);

[[nodiscard]] QByteArray journalContinuationToken(
  const QVector<ScanJournalBaseline>& baselines);

[[nodiscard]] QString usnVolumeKey(dedup::VolumeSerial volumeSerial);

enum class CandidateQueuePopResult : std::uint8_t
{
  Candidate,
  Timeout,
  Drained,
};

class CandidateQueue
{
public:
  CandidateQueue() = default;

  explicit CandidateQueue(int capacity);

  void setCapacity(int capacity);

  void setProducerCount(int producerCount);

  bool push(
    DiscoveredCandidate candidate,
    dedup::WorkScheduler::DescriptorLease descriptorLease,
    const std::atomic_bool* cancelRequested);

  CandidateQueuePopResult pop(
    DiscoveredCandidate* outCandidate,
    dedup::WorkScheduler::DescriptorLease* outDescriptorLease,
    int timeoutMs);

  void producerFinished();

  void close();

private:
  struct QueuedCandidate final
  {
    DiscoveredCandidate candidate;
    dedup::WorkScheduler::DescriptorLease descriptorLease;
  };

  QMutex m_mutex;
  QWaitCondition m_notEmpty;
  QWaitCondition m_notFull;
  std::deque<QueuedCandidate> m_queue;
  std::size_t m_capacity = 1;
  int m_activeProducers = 0;
  bool m_closed = false;
};

struct ResolvedJournalChange
{
  dedup::UsnChangeRecord change;
  QString indexedPath;
  // All cached paths for this physical identity. A rename has to pick the old path from the full
  // set, because taking just any row could delete the row of an unrelated hard link.
  QStringList indexedIdentityPaths;
  QString renameFromPath;
  QString resolvedPath;
  QString provenDirectoryPath;
  dedup::VolumeFileId provenDirectoryIdentity;
  dedup::MediaType mediaType = dedup::MediaType::Photo;
  bool indexedInScope = false;
  bool resolvedInScope = false;
  bool currentMediaFile = false;
  bool directoryChange = false;
  qsizetype schedulerScopeIndex = -1;
  QByteArray volumeKey;
};

// Context for native resolution, held by value. A caller may keep it in an operation ticket without
// keeping a rolling slot or its lambdas alive. The SQLite connection stays local to the reader
// thread that runs it.
struct JournalPageResolutionInputs final
{
  ScanJournalBaseline baseline;
  QByteArray authorizedVolumeKey;
  QStringList normalizedScopePrefixes;
  QStringList normalizedExcludedScopePrefixes;
  dedup::MediaMode mediaMode = dedup::MediaMode::Both;
  std::shared_ptr<dedup::WorkScheduler> workScheduler;
  std::shared_ptr<dedup::OperationHandleBudget> handleBudget;
  std::shared_ptr<ScanControl> scanControl;
  std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot;
  quint64 authorizationEpoch = 0;
  BoundedUsnOptions nativeOptions;
  std::function<void(const QString&)> observeIdentityLookupSql;
};

struct JournalPageResolutionResult final
{
  QVector<ResolvedJournalChange> changes;
  QString errorMessage;
  bool cancelled = false;
  bool relevantOrAmbiguousChange = false;
};

struct MaterializedJournalReplay final
{
  dedup::UsnReadPage page;
  JournalPageResolutionResult resolved;
  // The foreground journal path can't revalidate a queue row while its candidate is leased. Keep
  // such rows out of the native-reader fallback so none is admitted twice.
  bool deferred = false;
  // The queued effect couldn't be replayed from an immutable candidate. Use the page checkpoint
  // only as a fence for the native reader. The empty resolved vector doesn't mean the page was
  // applied.
  bool nativeFallback = false;
};

[[nodiscard]] std::optional<MaterializedJournalReplay> loadMaterializedJournalReplay(
  const QSqlDatabase& database,
  const dedup::JournalMaterializationWitness& witness,
  const ScanJournalBaseline& baseline,
  int maximumRows,
  QString* error);

[[nodiscard]] JournalPageResolutionResult resolveJournalPage(
  const QSqlDatabase& db,
  const dedup::UsnReadPage& page,
  const JournalPageResolutionInputs& inputs);

struct JournalPlanMaterializationInputs final
{
  std::shared_ptr<DbWriteCoordinator> writer;
  std::shared_ptr<dedup::WorkScheduler> scheduler;
  std::shared_ptr<const dedup::ScopeAuthorizationSnapshot> authorizationSnapshot;
  std::shared_ptr<ScanControl> scanControl;
  BoundedUsnOptions nativeOptions;
  qint64 sessionId = 0;
  dedup::DiscoveryCandidatePlanIdentity identity;
  QVector<ScanJournalBaseline> baselines;
  QString databasePath;
  QStringList scopes;
  QStringList normalizedScopePrefixes;
  QStringList normalizedExcludedScopePrefixes;
  dedup::MediaMode mediaMode = dedup::MediaMode::Both;
  QString operationId;
  std::function<void(qint64)> observeCommittedMembership;
};

struct JournalPlanMaterializationResult final
{
  bool complete = false;
  bool deferred = false;
  bool staleIdentity = false;
  qint64 discoveredCandidates = 0;
  QString error;
};

[[nodiscard]] JournalPlanMaterializationResult materializeJournalPlan(
  JournalPlanMaterializationInputs inputs);

}  // namespace scan_internal
