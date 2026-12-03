# Roadmap

| Area | Status |
| --- | --- |
| Engineering, C++ API, and CLI | Shipped in v0.1.0 |
| Typed columnar storage and CSV loading | Shipped in v0.1.0. Database imports, NULL bitmaps, and type inference added in v0.2.0. |
| SQL lexer, parser, binding, and execution | Shipped in v0.2.0 for the [documented dialect](sql-support.md). |
| Projection, filter, limit, aggregation, joins, ordering, and EXPLAIN | Shipped in v0.2.0. |
| Persistent table snapshots and local workbench | Shipped in v0.2.0. |
| Wider SQL and data model | Non-recursive CTEs and FROM/JOIN subqueries shipped in v0.3.0. Set operators, right, full outer, and cross joins, ranking and framed aggregate windows, aggregate FILTER, and QUALIFY implemented for v0.4.0. Planned scalar and correlated subqueries, numeric RANGE offsets and more window functions, dates, decimal values, keys, and secondary indexes. |
| Vector search | Dense vectors, exact SQL search, persistent IVF indexes, append-aware search, incremental refresh, and recall benchmarks implemented for v0.4.0. Planned parallel vector scoring, index maintenance after table rewrites, and more metrics and index families. |
| Batch execution and optimization | Projected reads shipped in v0.3.0. Column blocks, numeric statistics and block pruning, and incremental imports implemented for v0.4.0. Planned vectorized operators, richer statistics and cost-based join selection. |
| Local deployment and reproducibility | Pinned container build, Compose profile, and container smoke test shipped in v0.3.0. |
| Resource limits, parallelism, and out-of-core execution | Optional row-scan and container limits shipped in v0.3.0. Managed working-memory limits, disk-backed sort and equality joins, and parallel filtered counts implemented for v0.4.0. Planned spillable grouping and broader worker scheduling. |
| Durable transactions and interoperability | Recoverable per-table commits, checksum verification, and verified backups implemented for v0.4.0. Planned database-wide transactions, online block reclamation, Parquet, Arrow interchange, and Python bindings. |

The next milestones should widen the SQL subset, improve query plans with measured workloads, and decide durability and compatibility contracts before stabilizing the format.
