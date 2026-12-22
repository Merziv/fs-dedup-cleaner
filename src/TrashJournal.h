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
    // Where the file is now, for recovery. New operations leave it empty before recycling, and
    // after a verified shell move it is the path below $Recycle.Bin. Older operations may still
    // have a reversible staging path in the same directory.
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
    // A handle-relative rename on a FAT-family filesystem can change the 64-bit directory-entry
    // index. nullopt keeps the current 16-byte ID.
    std::optional<QByteArray> fileId;
  };

  struct ReconcileDecision
  {
    // Reconciliation accepts only Reconciled, RolledBack, or Failed.
    ItemState state = ItemState::Failed;
    std::optional<QString> stagedPath;
    QString error;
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

  // Updates the recovery locator, physical ID, state and error atomically while the operation is
  // unfinished.
  [[nodiscard]] static Result<ItemRecord>
    updateItem(QSqlDatabase& database, const ItemUpdate& update);

  // Applies all updates in one transaction with the same per-item rules as updateItem. One rejected
  // update rolls back the whole batch.
  [[nodiscard]] static Result<QVector<ItemRecord>>
    updateItems(QSqlDatabase& database, const QVector<ItemUpdate>& updates);

  // Valid final states are Moved, Reconciled and RolledBack. Failed items can still be recovered,
  // so their operation has to stay unfinished until every item reaches a completed state.
  [[nodiscard]] static Result<OperationRecord> finishOperation(
    QSqlDatabase& database, qint64 operationId, OperationState finalState, QString error = {});

  // Returns all items of unfinished operations, including the finished items, so startup recovery
  // can close an operation that crashed between its last item write and its final write.
  [[nodiscard]] static Result<QVector<ItemRecord>> loadIncompleteItems(QSqlDatabase& database);

  // Runs the callback for one item and turns its outcome into the update that startup recovery
  // saves. Callback errors become retryable Failed items. Only Cancelled is returned as an error.
  // Does not touch the database, so callers may run it off the writer thread.
  [[nodiscard]] static Result<ItemUpdate>
    decideItem(const ReconcileCallback& callback, const ItemRecord& item);
};
