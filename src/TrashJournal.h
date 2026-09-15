#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QVector>
#include <QtCore/QtGlobal>
#include <QtSql/QSqlDatabase>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>

class TrashJournal final
{
public:
  enum class OperationState : std::uint8_t
  {
    Pending,
    Staged,
    Moved,
    Reconciled,
    RolledBack,
    Failed,
  };

  enum class ItemState : std::uint8_t
  {
    Pending,
    Staged,
    Moved,
    Reconciled,
    RolledBack,
    Failed,
  };

  enum class ErrorCode : std::uint8_t
  {
    InvalidDatabase,
    DatabaseNotOpen,
    UnsupportedDatabaseDriver,
    InvalidArgument,
    InvalidState,
    NotFound,
    CorruptRecord,
    CorruptSchema,
    UnsupportedSchemaVersion,
    TransactionFailed,
    PrepareFailed,
    ExecutionFailed,
    CommitFailed,
    CallbackFailed,
    Cancelled,
  };

  struct Error
  {
    ErrorCode code = ErrorCode::InvalidArgument;
    QString message;
    QString driverText;
    QString databaseText;
    QString nativeErrorCode;
  };

  template<typename T>
  using Result = std::expected<T, Error>;

  struct OperationRecord
  {
    qint64 operationId = 0;
    OperationState state = OperationState::Pending;
    qint64 createdAtMs = 0;
    qint64 updatedAtMs = 0;
    std::optional<qint64> finishedAtMs;
    QString error;
  };

  struct ItemInput
  {
    QString originalPath;
    QString pathKey;
    quint64 volumeSerial = 0;
    QByteArray fileId;          // Exactly 16 bytes.
    QByteArray expectedSha256;  // Exactly 32 raw digest bytes.
  };

  struct ItemRecord
  {
    qint64 itemId = 0;
    qint64 operationId = 0;
    qint64 ordinal = 0;
    ItemState state = ItemState::Pending;
    QString originalPath;
    // Current durable recovery locator. New operations leave it empty before
    // recycling; after a verified shell move it is the path below $Recycle.Bin.
    // Older operations may retain a reversible same-directory staging path.
    QString stagedPath;
    QString pathKey;
    quint64 volumeSerial = 0;
    QByteArray fileId;
    QByteArray expectedSha256;
    QString error;
    qint64 createdAtMs = 0;
    qint64 updatedAtMs = 0;
  };

  struct BegunOperation
  {
    OperationRecord operation;
    QVector<ItemRecord> items;
  };

  struct ItemUpdate
  {
    qint64 itemId = 0;
    std::optional<QString>
      stagedPath;  // nullopt preserves the current recovery locator; empty clears it.
    ItemState state = ItemState::Pending;
    QString error;
    // A handle-relative rename on FAT-family filesystems can refresh the
    // 64-bit directory-entry index. nullopt preserves the current 16-byte ID.
    std::optional<QByteArray> fileId;
  };

  struct ReconcileDecision
  {
    // Reconciliation accepts only Reconciled, RolledBack, or Failed.
    ItemState state = ItemState::Failed;
    std::optional<QString> stagedPath;
    QString error;
  };

  struct ReconcileReport
  {
    qint64 itemsLoaded = 0;
    qint64 callbacksInvoked = 0;
    qint64 reconciled = 0;
    qint64 rolledBack = 0;
    qint64 failed = 0;
    qint64 operationsFinished = 0;
    qint64 operationsRemaining = 0;
  };

  using ReconcileCallback = std::function<Result<ReconcileDecision>(const ItemRecord&)>;

  TrashJournal() = delete;

  [[nodiscard]] static constexpr int schemaVersion() noexcept
  {
    return 1;
  }

  // The database must be an already-open QSQLITE connection used from its owning thread.
  [[nodiscard]] static Result<void> ensureSchema(QSqlDatabase& database);

  // Inserts the operation and every pending item in one transaction.
  [[nodiscard]] static Result<BegunOperation>
    beginOperation(QSqlDatabase& database, const QVector<ItemInput>& items);

  // Updates the current recovery locator, refreshed physical ID, state, and
  // error atomically while the operation is unfinished.
  [[nodiscard]] static Result<ItemRecord>
    updateItem(QSqlDatabase& database, const ItemUpdate& update);

  // Applies every update in one transaction with the same per-item rules as
  // updateItem. Any rejected update rolls the whole batch back.
  [[nodiscard]] static Result<QVector<ItemRecord>>
    updateItems(QSqlDatabase& database, const QVector<ItemUpdate>& updates);

  // Valid final states are Moved, Reconciled, and RolledBack. Failed items remain recoverable,
  // so their operation must stay unfinished until every item reaches a completed state.
  [[nodiscard]] static Result<OperationRecord> finishOperation(
    QSqlDatabase& database, qint64 operationId, OperationState finalState, QString error = {});

  // Returns all items belonging to unfinished operations, including terminal items. This lets
  // startup recovery finish an operation after a crash between its last item write and final write.
  [[nodiscard]] static Result<QVector<ItemRecord>> loadIncompleteItems(QSqlDatabase& database);

  // Runs the callback for one item and normalises its outcome into the update reconcileStartup
  // persists: callback errors become retryable Failed items; only Cancelled is returned as an
  // error. Performs no database access, so callers may run it off the writer thread.
  [[nodiscard]] static Result<ItemUpdate>
    decideItem(const ReconcileCallback& callback, const ItemRecord& item);

  // TrashJournal performs no filesystem I/O. The callback may inspect paths and perform only
  // non-destructive/reversible recovery; it must never permanently delete or overwrite a file.
  // Callback errors are persisted as retryable Failed items. SQL errors stop reconciliation.
  [[nodiscard]] static Result<ReconcileReport>
    reconcileStartup(QSqlDatabase& database, const ReconcileCallback& callback);
};
