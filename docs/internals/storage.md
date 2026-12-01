# Columnar storage

## Purpose and interfaces

Analytical workloads often read a subset of a dataset's columns. Stratum stores each column in a separate homogeneous buffer so a caller can traverse one typed sequence directly. `Schema` stores ordered `ColumnDefinition` values and provides `find(name)`. `Column` exposes its type, size, checked element access, and a contiguous typed view. `Table` combines definitions and buffers and provides the row count and indexed or named column access.

## Ownership and invariants

A `Schema` validates that it has at least one column, every name is nonempty and unique, and every type is supported. A `Column` owns a variant of vectors. Integers and doubles occupy contiguous vector elements. `Boolean` is a one-byte enum that also supplies a contiguous view. Strings occupy contiguous `std::string` objects whose payloads have their own storage as needed. A table validates column count, types in schema order, and equal lengths during construction.

Copying a table copies its buffers. Moving it transfers ownership. A reference or span borrows the owner's storage. Discard a borrowed view before moving, replacing, or destroying its owner. The API disallows obtaining views and references directly from temporary owners. Use moved-from owners for destruction or reassignment. `Column::at<T>` checks bounds and type. Indexing the span returned by `values<T>` requires the caller to stay within its size.

Manual column construction checks the active storage alternative. The CSV reader applies its own value-domain validation. A caller constructing a `Column` directly controls the objects in the underlying vector.

## Cost and design choices

For `C` columns, constructing a table validates metadata in O(C). Schema construction hashes names for uniqueness and is linear in total name bytes on average. Name lookup compares up to C names. Index lookup, row count, type check, and span creation are O(1). Scanning one column is O(R) for R rows. Deep copies cost O(R × C) element operations plus any variable-length bytes copied.

An array of row structs would improve locality for full-row materialization and complicate reads of a single column. A shared buffer with offsets would reduce allocations for some string workloads while adding ownership and bounds metadata. Separate vectors keep lifetimes visible, permit contiguous numeric reads, and make full-row preview visit several buffers. The [performance guide](../performance.md) measures one in-memory column workload.

Nullable SQL columns use an optional packed validity bitmap. An empty bitmap denotes an entirely present column. `value_at` returns an owned scalar or NULL. `at<T>` rejects NULL positions, and `values<T>` exposes raw typed storage with placeholder elements at those positions. Inspect the bitmap before reading a borrowed nullable span. Fixed-size batches, pooled strings, and memory budgets are future experiments. [Persistence and execution details](database.md)
