# Roadmap

| Milestone | Target | Scope | Status |
| --- | --- | --- | --- |
| 0 | v0.1.0-alpha | CMake, library, CLI, development tooling, CI | Implemented |
| 1 | v0.1.0 | Typed storage, CSV ingestion, schema inspection, row preview | Implemented |
| 2 | v0.2.0 | C++ scan, projection, filter, limit, COUNT, SUM, MIN, MAX, AVG | Planned |
| 3 | v0.3.0 | SQL lexer, parser, AST, binding, and plans for a restricted SELECT grammar | Planned |
| 4 | v0.4.0 | GROUP BY, ORDER BY, predicates, aliases, hash aggregation, NULL and validity, EXPLAIN | Planned |
| 5 | v0.5.0 | Record batches, selection vectors, and scalar versus vectorized measurements | Planned |
| 6 | v0.6.0 | Parallel scan and aggregation, deterministic merging, worker scaling, ThreadSanitizer | Planned |
| 7 | v0.7.0 | Predicate pushdown, pruning, folding, estimates, plan ordering and visualization | Planned |
| 8 | v0.8.0 | Versioned columnar files, bounds checks, corruption detection, compression and mapping experiments | Planned |
| 9 | v0.9.0 | SIMD, joins, dictionary encoding, Parquet, Arrow interchange, Python bindings, profiling, memory budgeting | Planned |
| 10 | v1.0.0 | Evaluate API, grammar, file compatibility, measurements, documentation, and platform stability | Planned |

Each milestone will define its semantics and release tests before expanding the public surface. Optimizations will be checked against unoptimized results. SQL differential tests can use an external reference engine in development. File persistence will document compatibility and durability guarantees once tested.
