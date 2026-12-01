# Engine and CLI boundaries

## Purpose and public entry points

`stratum::Engine` exposes two `load_csv` overloads and keeps input-format details inside the library. It has no catalog or mutable state. A loaded `Table` belongs to the caller and can outlive the engine. `stratum::version()` returns a view into an immutable build-time version string with static lifetime. Native applications link `stratum::engine` and do not need the CLI.

The CLI owns parsing and output. `inspect` visits schema metadata, which adds O(C) work after the file load for C columns. `preview` visits `min(limit, row_count) × C` cells after loading, plus the bytes it writes. Both operations borrow the table while formatting. A preview limit constrains result output without limiting validation or memory use.

Expected library failures use `stratum::Error` with a stable `ErrorCode` and human-readable context. Types and bounds are checked before access. I/O and data errors propagate to the CLI, which converts them to diagnostics and exit codes. Standard exceptions such as allocation failure also propagate through the library. No partial table becomes visible to a caller.

## SQL entry point

`stratum::Database` owns the catalog and supports persistent directory or in-memory sessions. Each `execute` returns owned column definitions, values, and measurements. The CLI uses this API for `sql` and `import`. The optional workbench calls the CLI, so browser operations use the same parser and persistence path. [Database internals](database.md)

## Design choices

An owning result allows multiple independent loads without a shared registry. A catalog could give tables names and help SQL binding, but it would add lookup rules and lifecycle decisions before any query consumes them. Writing CLI output inside the library would tie embedding callers to a terminal representation. The interface leaves future batch or query APIs open and keeps text formatting in the CLI.
