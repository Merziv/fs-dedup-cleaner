#pragma once

#include "DatabaseSchema.h"

#include <QtCore/QString>
#include <QtCore/QVector>

namespace test_support {

// The cache keeps a small, explicit set of indexes. The schema tests run EXPLAIN QUERY PLAN on a
// production-shaped query for every entry below. A replacement index must still prepare and use the
// same limited access path.
struct ProductionQueryIndexManifestEntry final
{
  QString queryName;
  QString indexName;
  QString explainSql;
  // A full publication swaps the table objects, so SQLite moves the equivalent staging indexes onto
  // `files`. Production SQL looks up the paired name at runtime. The manifest keeps both names so
  // the schema/EXPLAIN gates work before and after a swap.
  QString alternateIndexName;
};

inline const QVector<ProductionQueryIndexManifestEntry>& productionQueryIndexManifest()
{
  // Literal, read-only EXPLAIN shapes with no user paths or file content. The predicates mirror the
  // partial-index predicates, so SQLite can't silently fall back to a full table scan.
  static const QVector<ProductionQueryIndexManifestEntry> manifest{
    {QStringLiteral("canonical_path_lookup"),
     QStringLiteral("idx_files_dir_leaf_unique"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT files.file_id FROM file_directories AS dir "
       "INDEXED BY idx_file_directories_dir_key "
       "JOIN files INDEXED BY idx_files_dir_leaf_unique ON files.dir_id=dir.dir_id "
       "WHERE dir.dir_key=X'00' AND files.leaf_name='a' LIMIT 1"),
     QStringLiteral("idx_scan_publish_dir_leaf_unique")},
    {QStringLiteral("validation_untracked_keyset"),
     QStringLiteral("idx_files_dir_leaf_unique"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT files.file_id FROM file_directories AS dir "
       "INDEXED BY idx_file_directories_dir_key "
       "JOIN files INDEXED BY idx_files_dir_leaf_unique ON files.dir_id=dir.dir_id "
       "WHERE files.leaf_name<>'' ORDER BY dir.dir_key,files.leaf_name LIMIT 1"),
     QStringLiteral("idx_scan_publish_dir_leaf_unique")},
    {QStringLiteral("validation_unverified_age"),
     QStringLiteral("idx_files_validation_unverified"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT file_id FROM files "
       "INDEXED BY idx_files_validation_unverified "
       "WHERE last_successful_ms=0 AND volume_serial<>0 "
       "ORDER BY volume_serial,last_attempt_ms,first_indexed_ms,file_id LIMIT 1"),
     QStringLiteral("idx_scan_publish_validation_unverified")},
    {QStringLiteral("validation_verified_age"),
     QStringLiteral("idx_files_validation_verified"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT file_id FROM files "
       "INDEXED BY idx_files_validation_verified "
       "WHERE last_successful_ms>0 AND volume_serial<>0 "
       "ORDER BY volume_serial,last_successful_ms,first_indexed_ms,file_id LIMIT 1"),
     QStringLiteral("idx_scan_publish_validation_verified")},
    {QStringLiteral("invalid_cache_cleanup"),
     QStringLiteral("idx_files_invalid_cache_rows"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT file_id FROM files INDEXED BY idx_files_invalid_cache_rows "
       "WHERE length(hash)<>32 LIMIT 1"),
     QStringLiteral("idx_scan_publish_invalid_cache_rows")},
    {QStringLiteral("duplicate_group_load"),
     QStringLiteral("idx_files_group_active"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT file_id "
       "FROM files INDEXED BY idx_files_group_active "
       "WHERE media_type=1 AND typeof(hash)='blob' AND length(hash)=32 "
       "AND dir_id>0 AND leaf_name<>'' LIMIT 1"),
     QStringLiteral("idx_scan_publish_group_active")},
    {QStringLiteral("duplicate_file_path_load"),
     QStringLiteral("idx_files_group_active"),
     QStringLiteral(
       "EXPLAIN QUERY PLAN SELECT dir.dir_path || files.leaf_name "
       "FROM files INDEXED BY idx_files_group_active "
       "JOIN file_directories AS dir ON dir.dir_id=files.dir_id "
       "WHERE files.media_type=1 AND files.hash="
       "X'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' "
       "AND typeof(files.hash)='blob' AND length(files.hash)=32 "
       "AND files.size_bytes=1 AND files.width=-1 AND files.height=-1 "
       "AND files.dir_id>0 AND files.leaf_name<>'' "
       "ORDER BY dir.dir_path || files.leaf_name LIMIT 1"),
     QStringLiteral("idx_scan_publish_group_active")},
    // The exact statement startup runs, unhinted: the planner has to find the index itself.
    {QStringLiteral("startup_missing_run_preflight"),
     QStringLiteral("idx_files_seen"),
     QStringLiteral("EXPLAIN QUERY PLAN ") + dedup::missingRunPreflightSql(),
     QStringLiteral("idx_scan_publish_seen")}};
  return manifest;
}

}  // namespace test_support
