# Database internals

## Parser, binding, and execution

`Database::execute` parses one statement into an AST. The parser bounds input bytes and expression depth. Binding resolves column names and source qualifiers once, infers expression types, validates predicate types, assigns aggregate slots, and replaces group references with slots in each group key. The executor walks source row indexes and reads only the cells used by expressions. Results own their values.

Simple equality joins build an in-memory hash index for the right table. A right table with R rows takes O(R) expected work to index. Probing L left rows takes O(L + output) expected work in the absence of other join steps. A general join condition can examine L × R pairs. Hash grouping uses one state per distinct key. Group rows are emitted in first-encounter order before explicit ordering. Unordered LIMIT can terminate a scan early. ORDER BY uses a bounded heap when a limit exists and keeps at most offset plus the requested rows and one optional truncation probe. DISTINCT tracks the keys it has seen. A plain COUNT(*) and DESCRIBE read metadata only.

`rows_scanned` counts root scan rows, right rows used for hash indexes, and right candidates examined by joins. It is not a storage-I/O counter. The elapsed measurement includes parsing, binding, catalog access, and execution. A persisted query loads complete column buffers for its referenced tables and shares a single loaded snapshot for repeated references to the same table in that statement.

## Directory storage

A database directory contains `stratum.meta` and a `TABLE.stbl` file for each table. Version 1 table files begin with the Stratum signature and the row and column counts. Ordered column headers record name, type, and nullability before the column payloads. Numeric buffers use little-endian 64-bit values, Booleans use one byte, and strings have 64-bit length prefixes. An optional packed bitmap marks present values per column. On little-endian hosts numeric payloads are transferred as contiguous blocks.

The reader checks the version, flags, lengths, schema invariants, bitmap shape, valid Boolean values, finite floating-point values, and trailing data when reading a full table. Metadata-only operations verify the header and a minimum payload size. Content checksums are not part of this format. Header limits are 4,096 columns, 64 KiB per column name, and 256 MiB per string cell in a snapshot.

The first open initializes an empty directory. Each persistent mutation takes an exclusive `.stratum-write` directory lock, builds an independent replacement, writes and closes a staging file, and renames the file over the old snapshot on the same filesystem. A failed parse, conversion, constraint, or write leaves the previous committed file intact. Readers opening individual table files see whole snapshots on filesystems with atomic replacement. Independent readers can see different commit times across multiple tables. One Database object serializes calls. Multiple writers to the same directory may receive a database-busy error and retry.

If a writer is killed while holding the lock, confirm that no Stratum writer is running before removing the stale `.stratum-write` directory. Backups should be taken with writers stopped. Snapshot replacement has no fsync guarantee after power loss, and the format provides neither a write-ahead log nor multi-statement transactions. The implementation uses the standard filesystem rename operation. [C++ rename semantics](https://eel.is/c++draft/fs.op.rename)

## Workbench

`workbench/server.py` serves bundled files on 127.0.0.1. It checks the loopback Host and same-origin POSTs, bounds uploads and preview results, and calls the CLI with argument arrays. Every request goes through the same parser and catalog as the terminal. The browser has no database engine of its own. SQL drafts and history stay in its local storage. Python and the browser are optional for library or CLI consumers.
