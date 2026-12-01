# Learn C++ through Stratum

Build the `dev` preset first. Each example below can be saved as its own file and compiled with `c++ -std=c++20 example.cpp -o example`. The exercises start with the example and then point to the corresponding engine code.

## RAII and file lifetime

A resource-owning object's destructor runs when its scope ends, including during exception propagation. The engine keeps a binary file stream on the stack, so a failed load closes the file while unwinding. [Engine file loading](../src/core/engine.cpp)

```cpp
#include <fstream>
#include <string>

int main() {
    std::ifstream input("datasets/transactions.csv");
    std::string header;
    return std::getline(input, header) ? 0 : 1;
}
```

A common mistake is assuming a failed open throws by default. Change the filename, then distinguish a failed open from a successful open with no records. As a challenge, write a small RAII object that records elapsed time on every exit path. [C++ Core Guidelines, resource management](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#S-resource)

## Value semantics and copies

Copying a value produces an independent object. Stratum owns the schema and column buffers by value so embedding code can keep tables beyond the lifetime of the engine. [Table operations](../include/stratum/storage/table.hpp)

```cpp
#include <cassert>
#include <string>
#include <vector>

int main() {
    std::vector<std::string> original{"amount", "country"};
    auto copy = original;
    copy[0] = "total";
    assert(original[0] == "amount");
}
```

A common mistake is passing an owning vector by value when an operation only needs to read it. Compare a copied development table with a borrowed span and inspect which addresses differ. As a challenge, measure copy time as row count and string width grow. [C++ Core Guidelines, concrete types](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#S-concrete)

## References and const access

A reference aliases an existing object. A const reference allows observation through that alias while leaving ownership with the caller. A named lookup returns a const reference to a column owned by the table. [Table column access](../src/storage/table.cpp)

```cpp
#include <cassert>
#include <string>

int main() {
    std::string owner = "country";
    const std::string& borrowed = owner;
    owner = "amount";
    assert(borrowed == "amount");
}
```

A common mistake is returning a reference to a local object. Step through named lookup and identify the table that owns the returned column. As a challenge, explain why the deleted rvalue overload catches a direct borrow from a temporary but cannot detect every dangling reference. [C++ Core Guidelines, functions](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#S-functions)

## Constrained templates

A template defines an operation for several types. A concept specifies which types are valid before the compiler instantiates its body. `ColumnValue` and `Column::values<T>` share one checked implementation across the four supported scalar types. [Type concept](../include/stratum/types.hpp), [typed column access](../include/stratum/storage/column.hpp)

```cpp
#include <concepts>

template <std::integral T>
T twice(T value) {
    return static_cast<T>(value + value);
}

int main() {
    return twice(21) == 42 ? 0 : 1;
}
```

A common mistake is expecting a compile-time constraint to tell which type a runtime buffer holds. Try `twice(2.5)`, then compare that compilation error with accessing a double column through `values<std::int64_t>()`. As a challenge, add a distinct integer type on an exercise branch and account for schema, conversion, storage, and tests. [C++ draft, template constraints](https://eel.is/c++draft/temp.constr)

## Move semantics

`std::move` casts an expression so an overload can transfer ownership. It does not itself transfer storage. The CSV loader moves completed vectors into columns so each data buffer can reach the table without a deep copy. [CSV load implementation](../src/io/csv.cpp)

```cpp
#include <cassert>
#include <utility>
#include <vector>

int main() {
    std::vector<int> source{1, 2, 3};
    auto destination = std::move(source);
    assert(destination.size() == 3);
    source = {4};
}
```

A common mistake is assuming every moved-from object is empty or that moving a const vector transfers its allocation. Add copy and move counters to a small element type and compare the results. As a challenge, trace copies of metadata and moves of data through `read_csv`. [C++ Core Guidelines, moving objects](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#c64-a-move-operation-should-move-and-leave-its-source-in-a-valid-state)

## Contiguous views with std::span

A span pairs a pointer with an extent over existing contiguous storage. Passing it by value copies the view. Stratum returns spans so scan loops can use typed buffers without copying them. [Column spans](../include/stratum/storage/column.hpp)

```cpp
#include <array>
#include <cassert>
#include <span>

int main() {
    std::array values{10, 20, 30};
    std::span<const int> view(values);
    assert(view.subspan(1).front() == 20);
}
```

A common mistake is retaining a span across a vector reallocation. Write a function that counts elements larger than 15 using a span. As a challenge, return matching row indices while keeping the result independent of the source buffer. [C++ draft, span](https://eel.is/c++draft/span.overview)

## Variants and visitation

A variant owns one of a closed set of alternatives. The CSV reader visits each column's active vector to choose conversion without per-cell type tags. [Column storage alternatives](../include/stratum/storage/column.hpp), [CSV conversion](../src/io/csv.cpp)

```cpp
#include <iostream>
#include <string>
#include <variant>

int main() {
    std::variant<int, std::string> value = std::string("Italy");
    std::visit([](const auto& item) { std::cout << item << '\n'; }, value);
}
```

A common mistake is using `std::get<T>` before checking the active alternative. Add a double branch and compare `get_if` with visiting all alternatives. As a challenge, prototype a validity bitmap alongside a typed span and distinguish presence from the value itself. [C++ draft, variant](https://eel.is/c++draft/variant.general)

## Cache locality

A sequential scan over one dense vector can reuse cache lines without fetching unrelated row fields. Stratum's benchmark measures this pattern by scanning a contiguous double column. [Amount scan workload](../benchmarks/stratum_bench.cpp)

```cpp
#include <array>
#include <iostream>

int main() {
    std::array<double, 4> amounts{120.5, 250.0, 80.25, 300.0};
    double total = 0.0;
    for (double amount : amounts) {
        total += amount;
    }
    std::cout << total << '\n';
}
```

A common mistake is treating one tiny input as representative or letting the compiler eliminate the measured loop. Compare an array of row structs and separate arrays using identical inputs and work. As a challenge, vary working-set size and record where throughput changes. [C++ draft, vector](https://eel.is/c++draft/vector.overview), [Google Benchmark user guide](https://github.com/google/benchmark/blob/v1.9.1/docs/user_guide.md)

## Further exercises

The following are optional experiments ahead of their roadmap milestones.

- Implement checked integer SUM and compare its overflow policy with the CSV integer boundary checks.
- Implement a small recursive-descent parser for parenthesized arithmetic. Draw its call tree, then add a token and test malformed input.
- Split a fixed span into independent ranges and reduce them with `std::jthread`. Merge partials in fixed order and compare the result with a scalar reference. [C++ draft, jthread](https://eel.is/c++draft/thread.jthread.class)
- Write a scalar integer sum and compare a SIMD implementation with the scalar result over lengths that are not multiples of the lane count. [Arm Neon intrinsics](https://arm-software.github.io/acle/neon_intrinsics/advsimd.html)

## Trace a SQL statement

The parser turns text into a tree of expressions. Binding resolves names and folds source offsets into numeric slots. The row loop can then read a typed column without resolving names again. Step through `SELECT country, SUM(amount) FROM orders GROUP BY country` and inspect the AST before and after binding. As a follow-up, add a scalar function with explicit argument checks and tests for NULL input. [Parser](../src/sql/parser.cpp), [expression binding](../src/sql/expression.cpp), [query execution](../src/sql/select.cpp)

## Compare a hash join with a nested loop

An equality join can index right-hand keys once and probe that index for each left-hand row. Examine the plans for `a.id = b.id` and `a.id + 1 = b.id`. Record how the number of scanned candidates changes as the right table grows. As a follow-up, add an optimization that recognizes an equality conjunct while preserving the other condition. [Join planning and scanning](../src/sql/select.cpp)
