# Changelog

## Unreleased

- Added persistent IVF vector indexes for cosine and Euclidean search, explicit probe counts, and index status and work metrics.
- Keep IVF queries current after SQL inserts and CSV appends, with `REFRESH INDEX` for incremental maintenance.
- Added framed aggregate and value windows, windows over grouped results, and aggregate `FILTER (WHERE ...)`.
- Added scalar subqueries, `EXISTS`, and subquery membership, including direct correlation to an outer row.
- Added `BEGIN`, `COMMIT`, and `ROLLBACK` across persistent tables and vector indexes.
- Added `QUALIFY` for filtering ranking windows and their output aliases.
- Added native vector columns, exact nearest-neighbor search, and typed vector CSV imports in the CLI and workbench.
- Added `UNION`, `INTERSECT`, and `EXCEPT` with `ALL` variants and compound ordering.
- Added right, full outer, and cross joins.
- Added `ROW_NUMBER`, `RANK`, and `DENSE_RANK` windows with partitioning and ordering.
- Added durable per-table commits, process-lifetime writer locks, checksum verification, and verified backups.
- Added immutable column blocks, CSV and SQL append, and migration from version 1 and 2 table files.
- Added numeric block pruning, parallel filtered counts, query working-memory limits, and disk-backed sorts and equality joins.
- Added crash recovery and larger-than-memory regression workloads.

## 0.3.0 — 2026-12-01

- Restyled the local workbench with notebook execution prompts, compact query tabs, and a light catalog. Added table filtering and Shift+Enter execution.
- Added non-recursive CTEs with shared materialization, and aliased derived tables in `FROM` and `JOIN`.
- Added indexed table snapshots that load only the columns a query uses. The engine can still read version 1 snapshots.
- Added a row-scan budget for SQL statements, an engine concurrency limit in the workbench, and logical storage-read metrics in query results.
- Added a pinned container build and a local Compose profile with persistent storage, memory and CPU limits, and a Linux smoke test.
- Added a deterministic benchmark for comparing projected reads on indexed and legacy snapshots.

## 0.2.0 — 2026-12-01

- Added local persistent and in-memory databases with SQL DDL, DML, and analytical queries.
- Added nullable typed columns, CSV imports with schema inference, hash joins, aggregation, bounded ordering, and metadata-only counts.
- Added an offline browser workbench for CSV import, query tabs, schema browsing, results, charts, plans, history, and CSV export.
- Added cross-platform SQL and snapshot tests plus an HTTP integration test.

## 0.1.0 — 2026-12-01

- Added the C++20 engine library, CLI, Debug and Release presets, and CMake installation support.
- Added in-memory schemas, typed columns, CSV ingestion with explicit schemas, and table inspection and preview.
- Added GoogleTest, separate sanitizer presets, a Google Benchmark harness, and a deterministic synthetic data generator.
- Added architecture decisions, subsystem internals, and learning exercises.

## 0.1.0-alpha — foundations milestone

- Established the library and CLI boundary, build configuration, CI, and version command.
