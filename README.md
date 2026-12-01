# Stratum

> A columnar analytical engine built from first principles.

Stratum is an embedded C++20 project for exploring how analytical databases store and process data. The initial release, v0.1.0, implements engineering foundations, typed columnar storage, and CSV ingestion. The core library uses only the C++ standard library and runs offline.

## What works today

- Load a headered CSV file into an in-memory table.
- Store columns as signed 64-bit integers, doubles, Booleans, or strings.
- Supply an explicit schema or use the file header with text columns.
- Inspect row counts and schema, preview rows, and borrow read-only typed column spans from C++.

Tables must fit in memory. The current release has no SQL interface, query operators, NULL values, persistence, type inference, or parallel execution. See the [CSV contract](docs/internals/csv.md) for precise input and conversion rules.

## Build and run

Use CMake 3.24+, Ninja, and a C++20 toolchain. The build targets Apple Silicon macOS and Linux with Apple Clang, Clang, or GCC. The core build requires no downloads once those tools are installed.

From the repository root, run:

```sh
cmake --preset release
cmake --build --preset release
build/release/stratum --version
build/release/stratum inspect datasets/transactions.csv
build/release/stratum preview datasets/transactions.csv --limit 10
```

The version command prints `stratum 0.1.0`. The untyped preview preserves the original numeric spelling, such as `120.50`. For typed inspection, pass the ordered schema:

```sh
build/release/stratum inspect datasets/transactions.csv \
  --schema transaction_id:int64,country:string,amount:double,year:int64
```

Install to a writable prefix with `cmake --install build/release --prefix "$PWD/build/install"`. C++ consumers can use `find_package(Stratum CONFIG REQUIRED)` and link `stratum::engine`. See [getting started](docs/getting-started.md) for an API example, Debug builds, and offline development setup.

## Architecture

The CLI calls the public `Engine` API. A streaming CSV reader validates the header and converts one record at a time into owned typed vectors. The resulting `Table` owns its schema and columns and offers read-only access. The [architecture](docs/architecture.md) describes the implemented boundaries and the planned query pipeline.

## Tests and benchmarks

```sh
cmake --preset dev -DSTRATUM_WARNINGS_AS_ERRORS=ON
cmake --build --preset dev
ctest --preset dev
```

The development preset enables the pinned GoogleTest dependency, C++ unit tests, API integration tests, and CLI workflow tests. AddressSanitizer and UndefinedBehaviorSanitizer have separate presets. The benchmark preset uses Google Benchmark to measure repeated CSV ingestion and in-memory scans over deterministic synthetic data. See the [benchmark methodology and measurements](docs/performance.md).

## Project direction

The next milestone adds scan, projection, filter, limit, and aggregates through C++. SQL parsing follows in a later milestone. The [roadmap](docs/roadmap.md) describes planned execution, optimization, and storage experiments.

Start with the [C++ learning guide](docs/cpp-learning-guide.md) or [contribution guide](CONTRIBUTING.md). Stratum is distributed under the [Apache License 2.0](LICENSE).

## References

- Resource ownership and interface conventions. [C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines)
- CSV conventions that informed the reader. [RFC 4180](https://www.rfc-editor.org/rfc/rfc4180)
- Development dependencies. [GoogleTest v1.15.2](https://github.com/google/googletest/releases/tag/v1.15.2), [Google Benchmark v1.9.1](https://github.com/google/benchmark/releases/tag/v1.9.1)
