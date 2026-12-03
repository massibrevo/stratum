# Database internals

## Parser, binding, and execution

`Database::execute` parses one statement into an AST. The parser bounds input bytes, expression depth, and nested SELECT depth. Binding resolves column names and source qualifiers, infers expression types, validates predicates, and collects the source-column slots used by projection, filters, join predicates, grouping, and ordering. The executor walks source row indexes and fetches cells from typed buffers. Derived tables produce owned rows. A referenced CTE materializes once and shares those rows across its uses in the statement.

Simple equality joins normally build a hash index for the right table. A right table with R rows takes O(R) expected work to index. Probing L left rows takes O(L + output) expected work in the absence of other join steps. A general join condition can examine L × R pairs. Hash grouping uses one state per distinct key. Group rows are emitted in first-encounter order before explicit ordering. Unordered LIMIT can terminate a scan early. ORDER BY with a limit uses a bounded heap while the candidates fit the budget. A plain COUNT(*) and DESCRIBE read metadata only.

For a simple numeric comparison or an AND of such comparisons, the executor consults exact per-block min/max values and can skip blocks outside the predicate range. The remaining blocks use the normal SQL evaluator. Parallelism is opt-in. The initial parallel path partitions single-table filtered COUNT(*) across independent readers and combines their counts.

The managed memory budget covers decoded persisted columns and major SELECT buffers. It accounts conservatively for retained results, grouping, DISTINCT, and CTEs. Temporary operator values, runtime allocations, thread stacks, and metadata count toward process RAM independently. Budgeted sorts write sorted runs and merge them with two input records at a time. Equality joins can use a disk-backed hash index when the estimated right-side index consumes too much budget. High-cardinality groups and oversized result sets fail with a resource-limit error. Use LIMIT or `--max-rows` to bound the returned rows.

Window queries buffer filtered rows or the groups that pass HAVING. They order each partition and reuse aggregate summaries in a range tree, so a moving frame does not rescan all its rows for every result. An aggregate range lookup takes logarithmic work in the partition size. Windows keep these buffers in managed memory and return a resource-limit error if they cannot fit.

The `rows_scanned` metric counts rows visited by scans and join processing, including nested SELECTs. Blocks excluded before reading increment `blocks_skipped`. Logical storage bytes include the metadata and the payloads read by query operators. OS buffering and read-ahead affect physical I/O. The `spill_bytes_written` metric counts scratch writes, including sorted-run merges and hash index updates.

## Directory storage

A database directory contains `stratum.meta` and a `TABLE.stbl` file for each table. Legacy files use version 1 or 2 and remain readable. The new table file is a versioned, checksummed manifest. It lists the schema, immutable segment names, cumulative row offsets, and optional numeric bounds for each segment. Segment files live in `.stratum-segments`. Each segment contains up to 4,096 rows and has a projected column layout with a CRC-32 for each payload. The streaming CSV importer also targets blocks no larger than about 4 MiB using an estimate of decoded input size. A larger single row can occupy its own block.

One writer holds an OS file lock across a mutation. It writes and synchronizes new blocks, synchronizes their directory, synchronizes the staged manifest, then publishes it by atomic replacement and synchronizes the database directory. Existing readers can continue using the manifest they opened. Old blocks remain addressable until the database is copied into a fresh verified directory.

An explicit transaction takes the root writer lock and creates a private generation. It hard-links committed manifests, their live blocks, and index files into that directory. Mutations publish replacement files inside the private generation, leaving the linked files immutable. COMMIT atomically replaces the root marker with the new generation's name and synchronizes the directory. Readers pin the generation found at statement start. The cost of starting a transaction grows with the number of tables, indexes, and live blocks.

The synchronization protocol assumes a local filesystem with correct locking, hard links, atomic rename, and durable synchronization. Independent single-table statements can still commit while a reader uses an active generation. A reader may see different standalone commits if it opens several tables. Use the backup command for a consistent, verified directory copy. [Backup and migration guide](../storage-recovery.md)

## Workbench

`workbench/server.py` serves bundled files on 127.0.0.1 by default. It checks the loopback Host and same-origin POSTs, bounds uploads and preview results, and limits concurrent CLI processes. It sets a deadline on read-only queries and can pass a row-scan budget to the CLI. Every query uses the same parser and catalog as the terminal. SQL drafts and history stay in browser storage. The optional [Compose profile](../container.md) uses the internal container interface and publishes it to a host loopback port.
