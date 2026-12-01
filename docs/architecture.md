# Architecture

## Implemented

```mermaid
flowchart LR
    UI["Optional loopback workbench"] --> CLI["Stratum CLI"]
    CLI --> DB["Database API"]
    CPP["Embedding application"] --> DB
    DB --> PARSE["SQL lexer and parser"]
    PARSE --> BIND["Name and type binding"]
    BIND --> EXEC["Scan, join, filter, aggregate, sort"]
    EXEC --> RESULT["Typed query result"]
    EXEC --> CATALOG["In-memory or directory catalog"]
    DB --> CSV["CSV ingestion"]
    CSV --> STORAGE["Typed column buffers"]
    CATALOG --> STORAGE
    CATALOG --> SNAPSHOTS["Versioned table snapshots"]
```

The C++ library owns parsing, binding, storage, and execution. CLI queries use the public `Database` API, and the optional workbench invokes the CLI without shell evaluation. Storage and CSV structures do not depend on SQL. Each statement produces a fully bound execution plan before scanning rows. DML builds a replacement table privately and commits only after validation succeeds.

- [Database, SQL, and workbench internals](internals/database.md)
- [Columnar storage](internals/storage.md)
- [CSV parsing and inference](internals/csv.md)
- [Engine and CLI boundaries](internals/interfaces.md)

## Planned

The current executor supports typed scans, equality hash joins, grouped aggregation, and bounded sort. Batch operators, a cost-based optimizer, statistics, indexes, parallel execution, and an out-of-core storage design are future engineering milestones. See the [roadmap](roadmap.md) and [decision records](adr/README.md).
