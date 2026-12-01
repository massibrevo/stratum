# Architecture

## Implemented in v0.1.0

```mermaid
flowchart LR
    CLI["stratum CLI"] --> API["Engine API"]
    CPP["Embedding application"] --> API
    CSV["CSV file"] --> IO["Record reader and typed conversion"]
    API --> IO
    IO --> TABLE["Table"]
    TABLE --> SCHEMA["Ordered schema"]
    TABLE --> COLUMNS["Typed column buffers"]
```

The CLI parses arguments and formats output. The engine is a stateless library entry point. The CSV reader decodes one record at a time and builds buffers locally. The table is returned by value after header, record width, and type validation succeed. Storage has no input-format dependencies and the public API has no CLI dependencies.

- [Columnar storage](internals/storage.md) covers invariants, ownership, access costs, and layout choices.
- [CSV ingestion](internals/csv.md) covers the input contract, parser states, numeric conversion, and failure cases.
- [Engine and CLI boundaries](internals/interfaces.md) covers API composition, diagnostics, and presentation.

## Planned query pipeline

```mermaid
flowchart LR
    SQL["SQL input"] --> AST["Lexer, parser, and AST"]
    AST --> BIND["Binder and catalog"]
    BIND --> LOGICAL["Logical plan"]
    LOGICAL --> OPT["Optimizer"]
    OPT --> PHYSICAL["Physical plan"]
    PHYSICAL --> EXEC["Execution operators"]
    EXEC --> RESULT["Query result"]
    EXEC --> STORAGE["Columnar storage"]
```

The planned stages in this diagram have no public interfaces in v0.1.0. Milestone 2 introduces a C++ operator interface ahead of SQL. A catalog, SQL parsing, binding, and plans follow in subsequent milestones. The plan will evolve as each stage is implemented. See the [roadmap](roadmap.md) and [decision records](adr/README.md).
