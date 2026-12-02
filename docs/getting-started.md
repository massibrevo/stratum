# Getting started

Install CMake 3.24 or newer, Ninja, and a compiler with a C++20 standard library. On macOS, use Apple Clang from the Xcode command-line tools. On Linux, select an installed GCC or Clang using `CXX=g++` or `CXX=clang++` at first configure.

```sh
cmake --preset release
cmake --build --preset release
build/release/stratum --help
```

The presets use Ninja. For another generator, configure directly with `cmake -S . -B build/direct -DCMAKE_BUILD_TYPE=Release`.

## Import and query from the CLI

```sh
build/release/stratum import orders datasets/transactions.csv --db stratum-data
build/release/stratum sql --db stratum-data 'SHOW TABLES;'
build/release/stratum sql --db stratum-data 'DESCRIBE orders;'
build/release/stratum sql --db stratum-data \
  'SELECT country, SUM(amount) AS revenue FROM orders GROUP BY country ORDER BY revenue DESC;'
```

By default, import infers types from the complete column. Pass `--text` to preserve decoded fields as strings or an ordered `--schema` to supply all types explicitly.

```sh
build/release/stratum import orders datasets/transactions.csv --db stratum-data --replace \
  --schema transaction_id:int64,country:string,amount:double,year:int64
```

A successful import creates one table. Use `--replace` to replace it or `--append` to add rows using its existing schema. Persistent imports with type inference make two passes through a seekable input. Supply a schema for a single-pass import. Use `stratum backup` to copy a consistent database while readers continue. [Backup and migration guide](storage-recovery.md)

`sql` reads one statement from standard input when no statement argument is given. Use `--max-rows N` to cap returned rows independently of SQL `LIMIT`, and `--max-scan-rows N` to cap row visits across the statement. Use `--csv` to export query results. With `--json`, columns include a static type when known, cells use JSON types, and INT64 cells use decimal strings to preserve their full precision in browser clients. JSON results also report elapsed time, rows scanned, logical snapshot bytes read by query operators, affected rows, and whether the result was truncated.

```sh
printf '%s\n' 'SELECT COUNT(*) AS orders FROM orders;' | \
  build/release/stratum sql --db stratum-data --json
```

`inspect FILE` and `preview FILE` still read a standalone CSV. They default to text columns. A preview prints tab-separated values and a header. `--limit 0` prints just the header, and the entire CSV is still validated. Diagnostics go to stderr. Success returns 0, input and runtime errors return 1, and invalid command usage returns 2.

## Open the workbench

For an isolated setup with persistent storage, use the [Docker Compose profile](container.md).

With Python 3.9 or newer, run:

```sh
python3 workbench/server.py --db stratum-demo --demo --open
```

`--demo` adds a 144-row synthetic sales table if missing. Omit it for your own data. `--open` opens the default browser. Alternatively, visit the printed loopback address. Use `--port 0` for an available port or `--binary` to select a different build. The native workbench defaults to four concurrent engine processes. To reduce concurrency or bound query work, use `--max-concurrent N` and `--query-scan-limit N`.

Use **Import CSV** to upload a headered file. The workbench suggests a table name. Filter the table list by name or expand a table to see its schema and preview its rows. Run an entire statement or the selected portion with **Run query**, Shift+Enter in the editor, Command+Enter, or Ctrl+Enter. The prompt shows the execution number for the current browser session. Press Escape then Tab to leave the editor by keyboard. **Explain** shows the execution plan for a SELECT. History and SQL drafts are scoped to this database in browser storage. The UI previews up to 1,000 result rows. Export from the CLI when you need more rows. Workbench uploads are limited to 32 MiB, and the CLI can import larger data that fits in memory.

A CMake installation puts the workbench under its data directory. With the default install directories:

```sh
cmake --install build/release --prefix "$PWD/build/install"
python3 build/install/share/stratum/workbench/server.py \
  --binary build/install/bin/stratum --db stratum-demo --demo --open
```

## Embed Stratum in C++

```cpp
#include <iostream>
#include <string>
#include <variant>

#include "stratum/database.hpp"
#include "stratum/error.hpp"

int main() {
    try {
        stratum::Database database; // Pass a directory here for persistence.
        (void)database.import_csv("orders", "datasets/transactions.csv");
        const auto result = database.execute(
            "SELECT country, SUM(amount) FROM orders GROUP BY country ORDER BY country");
        for (const auto& row : result.rows) {
            std::cout << std::get<std::string>(row[0]) << '\t' << std::get<double>(row[1]) << '\n';
        }
    } catch (const stratum::Error& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

Link the CMake target in your project:

```cmake
find_package(Stratum CONFIG REQUIRED)
target_link_libraries(my_executable PRIVATE stratum::engine)
```

Pass `-DCMAKE_PREFIX_PATH=/absolute/path/to/stratum/build/install` when configuring the consumer. With `add_subdirectory` link the same target without a package search. The existing [column access example](../examples/load_csv.cpp) uses the lower-level `Engine::load_csv` API.

## Work offline

Plain Debug and Release builds have no fetched dependencies. The `dev`, `asan`, and `ubsan` presets use GoogleTest. The `bench` preset uses Google Benchmark. To build those presets offline, verify the checksums in [CMakeLists.txt](../CMakeLists.txt) and supply the extracted source directories:

```sh
cmake --preset dev -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=/path/to/googletest-1.15.2
cmake --build --preset dev
ctest --preset dev
cmake --preset bench -DFETCHCONTENT_SOURCE_DIR_GOOGLEBENCHMARK=/path/to/benchmark-1.9.1
cmake --build --preset bench
```

Optional API documentation requires Doxygen. Configure a build with `-DSTRATUM_BUILD_DOCS=ON` and build the `stratum_docs` target. [FetchContent](https://cmake.org/cmake/help/latest/module/FetchContent.html), [Doxygen](https://www.doxygen.nl/manual/index.html)
