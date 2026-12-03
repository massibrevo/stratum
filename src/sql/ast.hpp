#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "stratum/storage/schema.hpp"

namespace stratum::detail {

struct ExpressionSubquery;
struct Row;

enum class ExprKind {
    literal,
    column,
    star,
    unary,
    binary,
    call,
    column_slot,
    group_slot,
    aggregate_slot,
    window,
    window_slot,
    projection_slot,
    subquery,
    outer_column,
};

enum class Operation {
    none,
    positive,
    negative,
    add,
    subtract,
    multiply,
    divide,
    modulo,
    concat,
    equal,
    not_equal,
    less,
    less_equal,
    greater,
    greater_equal,
    and_,
    or_,
    not_,
    is_null,
    is_not_null,
    like,
    in,
    between,
    count,
    sum,
    avg,
    min,
    max,
    abs,
    lower,
    upper,
    length,
    coalesce,
    case_,
    cast,
    make_vector,
    vector_dims,
    vector_normalize,
    vector_l2,
    vector_cosine_distance,
    vector_cosine_similarity,
    vector_dot,
    vector_negative_dot,
};

struct SortDirection {
    bool descending = false;
    bool nulls_first = false;
};

enum class FrameUnit { rows, range, groups };
enum class FrameBoundary { unbounded_preceding, preceding, current, following, unbounded_following };

struct FrameBound {
    FrameBoundary kind;
    std::size_t offset = 0;
};

struct WindowFrame {
    FrameUnit unit = FrameUnit::range;
    FrameBound first{FrameBoundary::unbounded_preceding};
    FrameBound last{FrameBoundary::current};
};

struct Expr {
    ExprKind kind = ExprKind::literal;
    std::size_t offset = 0;
    std::string text;
    std::string qualifier;
    Value literal;
    std::vector<Expr> args;
    std::size_t depth = 1;
    std::size_t slot = 0;
    std::optional<DataType> type;
    Operation operation = Operation::none;
    bool distinct = false;
    bool filtered = false;
    std::size_t dimensions = 0;
    std::size_t partition_keys = 0;
    std::size_t window_arguments = 0;
    std::vector<SortDirection> window_order;
    WindowFrame window_frame;
    std::shared_ptr<ExpressionSubquery> subquery;
    std::shared_ptr<std::function<Value()>> outer_value;
};

struct Projection {
    Expr expression;
    std::string alias;
};

struct Select;

struct Source {
    std::string table;
    std::string alias;
    std::unique_ptr<Select> query;
};

struct CommonTable {
    std::string name;
    std::vector<std::string> columns;
    std::unique_ptr<Select> query;
};

enum class JoinKind { inner, left, right, full, cross };

struct Join {
    Source source;
    Expr on;
    JoinKind kind;
};

struct Order {
    Expr expression;
    bool descending = false;
    bool nulls_first = false;
    std::optional<std::size_t> projection;
};

enum class SetKind { unite, intersect, except };

struct SetQuery {
    SetKind kind;
    bool all;
    std::unique_ptr<Select> left;
    std::unique_ptr<Select> right;
};

struct ApproximateSearch {
    std::string index;
    std::size_t probes;
};

struct Select {
    std::vector<CommonTable> common_tables;
    std::optional<SetQuery> combination;
    std::vector<Projection> projections;
    std::optional<Source> from;
    std::vector<Join> joins;
    std::optional<Expr> where;
    std::vector<Expr> group_by;
    std::optional<Expr> having;
    std::optional<Expr> qualify;
    std::vector<Order> order_by;
    std::optional<std::size_t> limit;
    std::optional<ApproximateSearch> approximate;
    std::size_t offset = 0;
    bool distinct = false;
    bool explain = false;
};

enum class SubqueryKind { scalar, exists, membership };

struct ExpressionSubquery {
    SubqueryKind kind;
    std::optional<Select> query;
    std::optional<DataType> value_type;
    std::function<Value(const Value*, const Row&)> evaluate;
};

struct Create {
    std::string table;
    std::vector<ColumnDefinition> columns;
    bool if_not_exists = false;
    std::optional<Select> select;
};

struct CreateVectorIndex {
    std::string name;
    std::string table;
    std::string column;
    std::string metric = "cosine";
    std::size_t lists = 16;
    bool replace = false;
};

struct DropIndex {
    std::string name;
    bool if_exists;
};

struct RefreshIndex {
    std::string name;
};

struct Drop {
    std::string table;
    bool if_exists = false;
};

struct Insert {
    std::string table;
    std::vector<std::string> columns;
    std::vector<std::vector<Expr>> rows;
    std::optional<Select> select;
};

struct Assignment {
    std::string name;
    Expr value;
};

struct Update {
    std::string table;
    std::vector<Assignment> assignments;
    std::optional<Expr> where;
};

struct Delete {
    std::string table;
    std::optional<Expr> where;
};

struct ShowTables {};
struct ShowIndexes {};
struct Describe {
    std::string table;
};

enum class TransactionStatement { begin, commit, rollback };

using Statement = std::variant<Select, Create, Drop, CreateVectorIndex, DropIndex, RefreshIndex,
                               Insert, Update, Delete, ShowTables, ShowIndexes, Describe,
                               TransactionStatement>;
inline constexpr std::size_t max_sql_bytes = 1024 * 1024;

[[nodiscard]] Statement parse_sql(std::string_view sql);
[[nodiscard]] std::vector<Statement> parse_sql_script(std::string_view sql);

} // namespace stratum::detail
