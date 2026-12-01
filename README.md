# Stratum

> A columnar analytical engine built from first principles.

Stratum is an embedded analytical database and local SQL workbench. It imports CSV files into typed, persistent tables and runs SQL through a standalone C++20 engine. The command-line tool and C++ library work offline with the standard library. The optional browser workbench uses Python's standard library.

## Start with the workbench

From the repository root, Docker Compose starts the workbench and keeps tables in a named volume.

```sh
docker compose up --build -d
```

Open [Stratum Workbench](http://127.0.0.1:8675) and use **Import CSV** to load `datasets/transactions.csv` or your own file. The [container guide](docs/container.md) covers storage, resource settings, and verification.

### Build and run locally

Install CMake 3.24+, Ninja, and a C++20 toolchain. Workbench users also need Python 3.9+.

```sh
cmake --preset release
cmake --build --preset release
python3 workbench/server.py --db stratum-demo --demo --open
```

The sample workspace opens with a sales query. Run SQL from the editor, click a table to inspect its columns, or import your own CSV. Results can be paginated, charted, or exported. The workbench listens only on the loopback address it prints.

![Stratum's notebook-style SQL editor showing a query and its sales results](docs/workbench.png)

## Use the CLI or C++ library

```sh
build/release/stratum --version
build/release/stratum import transactions datasets/transactions.csv --db stratum-data
build/release/stratum sql --db stratum-data \
  'SELECT country, COUNT(*) AS orders, SUM(amount) AS revenue
   FROM transactions GROUP BY country ORDER BY revenue DESC;'
```

Use the same database directory to reopen tables in another session. Add `--json` for scriptable results or `--db :memory:` for a disposable SQL statement. The standalone `inspect` and `preview` commands still read a CSV directly.

Install with `cmake --install build/release --prefix "$PWD/build/install"`. C++ applications can use `find_package(Stratum CONFIG REQUIRED)` and link `stratum::engine`. See [getting started](docs/getting-started.md) for the embedding API and all launch options.

## What v0.3.0 supports

- Persistent local or in-memory databases with `INT64`, `DOUBLE`, `BOOLEAN`, `TEXT`, and SQL `NULL`.
- CSV import with full-column type inference, an explicit schema, or lossless text mode.
- SQL filters, expressions, joins, grouping, aggregate functions, ordering, limits, and query plans.
- Non-recursive common table expressions and derived tables in `FROM` and `JOIN`.
- `CREATE TABLE`, `CREATE TABLE AS SELECT`, `INSERT`, `UPDATE`, `DELETE`, `DROP TABLE`, `SHOW TABLES`, and `DESCRIBE`.
- Indexed snapshots that read only the columns a query needs, metadata-only counts, equality hash joins, and bounded ordering.
- Optional row-scan budgets and per-query reporting for logical bytes read from storage.

The [SQL reference](docs/sql-support.md) defines the implemented dialect. Queries load referenced columns and intermediate results into memory. Imports and most writes still materialize the full table. Multi-statement transactions, secondary indexes, parallel execution, and disk spilling are listed in the [roadmap](docs/roadmap.md).

## Build and verify

```sh
cmake --preset dev -DSTRATUM_WARNINGS_AS_ERRORS=ON
cmake --build --preset dev
ctest --preset dev
```

The core build needs no dependency downloads. Developer presets opt into pinned GoogleTest and Google Benchmark archives. Separate AddressSanitizer and UndefinedBehaviorSanitizer presets cover the engine. The [performance guide](docs/performance.md) contains reproducible workloads and measured baselines.

## Project internals

Read the [architecture](docs/architecture.md), the [C++ learning guide](docs/cpp-learning-guide.md), or the [contribution guide](CONTRIBUTING.md). Stratum is distributed under the [Apache License 2.0](LICENSE).

The implementation uses only standard C++20 for the core. The CSV and SQL contracts draw on common conventions. [C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines), [RFC 4180](https://www.rfc-editor.org/rfc/rfc4180), [PostgreSQL SELECT reference](https://www.postgresql.org/docs/18/sql-select.html)
