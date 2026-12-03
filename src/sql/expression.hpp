#pragma once

#include <compare>
#include <limits>
#include <span>

#include "sql/ast.hpp"
#include "stratum/storage/column.hpp"

namespace stratum::detail {

class TableScan;

struct Field {
    std::string name;
    std::string qualifier;
    std::size_t source;
    std::size_t index;
    std::optional<DataType> type;
    const Column* column = nullptr;
    const std::vector<std::vector<Value>>* materialized = nullptr;

    const TableScan* scan = nullptr;

    [[nodiscard]] Value read(std::size_t row) const;
};

struct Aggregate {
    Operation operation;
    std::optional<Expr> input;
    std::optional<Expr> filter;
    std::optional<DataType> type;
    bool distinct;
};

enum class WindowFunction { row_number, rank, dense_rank, aggregate, first_value, last_value };

struct Window {
    WindowFunction function;
    std::vector<Expr> keys;
    std::size_t partition_keys;
    std::vector<SortDirection> ordering;
    WindowFrame frame;
    std::optional<Expr> input;
    std::optional<Expr> filter;
    Operation aggregate = Operation::none;
    std::optional<DataType> type;
};

inline constexpr std::size_t missing_row = std::numeric_limits<std::size_t>::max();

struct Row {
    std::span<const Field> fields;
    std::span<const std::size_t> positions;
    std::span<const Value> grouping;
    std::span<const Value> aggregates;
    std::span<const Value> windows = {};
    std::span<const Value> projected = {};

    [[nodiscard]] Value read(std::size_t slot) const;
};

void bind_expression(Expr& expression, std::span<const Field> fields,
                     std::vector<Aggregate>* aggregates = nullptr,
                     std::vector<Window>* windows = nullptr);
void require_boolean(const Expr& expression);
void bind_grouped(Expr& expression, std::span<const Expr> grouping);

[[nodiscard]] Value evaluate(const Expr& expression, const Row& row = {});
[[nodiscard]] bool matches(const Expr& expression, const Row& row);
[[nodiscard]] bool same_expression(const Expr& lhs, const Expr& rhs);
[[nodiscard]] std::strong_ordering compare(const Value& lhs, const Value& rhs);
[[nodiscard]] std::strong_ordering compare_order(const Value& lhs, const Value& rhs,
                                                 bool descending, bool nulls_first);
[[nodiscard]] std::int64_t checked_add(std::int64_t lhs, std::int64_t rhs);

struct ValueHash {
    [[nodiscard]] std::size_t operator()(const Value& value) const;
};

struct ValueEqual {
    [[nodiscard]] bool operator()(const Value& lhs, const Value& rhs) const;
};

struct KeyHash {
    [[nodiscard]] std::size_t operator()(const std::vector<Value>& key) const;
};

struct KeyEqual {
    [[nodiscard]] bool operator()(const std::vector<Value>& lhs,
                                  const std::vector<Value>& rhs) const;
};

} // namespace stratum::detail
