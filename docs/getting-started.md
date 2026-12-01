# Getting started

Install CMake 3.24 or newer, Ninja, and a compiler with a C++20 standard library. On macOS, use Apple Clang from the Xcode command-line tools. On Linux, select an installed GCC or Clang using `CXX=g++` or `CXX=clang++` at first configure. The default presets use Ninja. For another generator, configure directly with `cmake -S . -B build/direct -DCMAKE_BUILD_TYPE=Debug`.

```sh
cmake --preset debug
cmake --build --preset debug
build/debug/stratum --help
```

## Load a file from C++

The explicit schema matches the CSV header by name and order. The table owns the loaded data. Keep it alive while using an element reference or span.

```cpp
#include <iostream>
#include "stratum/engine.hpp"

int main() {
    using stratum::DataType;
    const stratum::Schema schema({
        {"transaction_id", DataType::int64},
        {"country", DataType::string},
        {"amount", DataType::double_precision},
        {"year", DataType::int64},
    });
    try {
        const auto transactions = stratum::Engine{}.load_csv("datasets/transactions.csv", schema);
        for (const double amount : transactions.column("amount").values<double>()) {
            std::cout << amount << '\n';
        }
    } catch (const stratum::Error& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

The [complete example](../examples/load_csv.cpp) is built by the `dev` preset. Run `build/dev/stratum_load_csv datasets/transactions.csv`.

For an installed library, first run `cmake --install build/release --prefix "$PWD/build/install"`. In the consuming project, add the following after declaring its executable:

```cmake
find_package(Stratum 0.1 CONFIG REQUIRED)
target_link_libraries(my_executable PRIVATE stratum::engine)
```

Pass `-DCMAKE_PREFIX_PATH=/absolute/path/to/stratum/build/install` when configuring the consumer. When embedding a checkout with `add_subdirectory`, link the same target without a package search.

## CLI behavior

`inspect FILE` prints row and column counts followed by column names and types. `preview FILE` prints tab-separated values and a header. The limit defaults to 10. A limit of zero prints the header. Each command validates and materializes the entire file before writing results. `--schema` accepts comma-separated `name:type` pairs. Use the C++ API to pass names containing commas or colons.

Preview escapes backslash, tab, carriage return, line feed, and other ASCII control bytes. Doubles use the classic locale and round-trip precision. Success returns 0, input and runtime errors return 1, and invalid command usage returns 2. Diagnostics go to stderr.

## Work offline

Plain Debug and Release builds have no fetched dependencies. The `dev`, `asan`, and `ubsan` presets use GoogleTest. The `bench` preset uses Google Benchmark. To build those presets offline, use the exact source versions and SHA-256 digests in [CMakeLists.txt](../CMakeLists.txt), then point CMake at the extracted sources:

```sh
cmake --preset dev -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=/path/to/googletest-1.15.2
cmake --build --preset dev
ctest --preset dev
cmake --preset bench -DFETCHCONTENT_SOURCE_DIR_GOOGLEBENCHMARK=/path/to/benchmark-1.9.1
cmake --build --preset bench
```

CMake trusts supplied source directories. Verify archive hashes before extracting a manually supplied dependency. See the CMake guidance on dependency overrides. [FetchContent](https://cmake.org/cmake/help/latest/module/FetchContent.html)

## Generate data and API docs

Python 3 is needed only for synthetic dataset generation. The four-row sample is already included.

```sh
python3 scripts/generate_transactions.py --rows 1000 --seed 42 \
  --output datasets/generated/transactions-1000.csv
cmake --preset debug -DSTRATUM_BUILD_DOCS=ON
cmake --build --preset debug --target stratum_docs
```

The last two commands require Doxygen and generate HTML in `build/debug/docs/html`. The documentation target reads public header comments. [Doxygen manual](https://www.doxygen.nl/manual/index.html)
