# Roadmap

| Area | Status |
| --- | --- |
| Engineering, C++ API, and CLI | Shipped in v0.1.0 |
| Typed columnar storage and CSV loading | Shipped in v0.1.0. Database imports, NULL bitmaps, and type inference added in v0.2.0. |
| SQL lexer, parser, binding, and execution | Shipped in v0.2.0 for the [documented dialect](sql-support.md). |
| Projection, filter, limit, aggregation, joins, ordering, and EXPLAIN | Shipped in v0.2.0. |
| Persistent table snapshots and local workbench | Shipped in v0.2.0. |
| Wider SQL and data model | Non-recursive CTEs and FROM/JOIN subqueries shipped in v0.3.0. Planned set operators, scalar and correlated subqueries, window functions, dates, decimal values, keys, and secondary indexes. |
| Batch execution and optimization | Projected reads on disk and storage-read metrics shipped in v0.3.0. Planned batches, predicate pushdown, join selection, and statistics. |
| Local deployment and reproducibility | Pinned container build, Compose profile, and container smoke test shipped in v0.3.0. |
| Resource limits, parallelism, and out-of-core execution | Optional statement scan limit and container resource bounds shipped in v0.3.0. Planned worker scheduling, thread-local aggregation, spilling, and engine memory budgets. |
| Durable transactions and interoperability | Planned crash recovery, stronger snapshot isolation, checksums, Parquet, Arrow interchange, and Python bindings. |

The next milestones should widen the SQL subset, improve query plans with measured workloads, and decide durability and compatibility contracts before stabilizing the format.
