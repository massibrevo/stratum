#include "sql/expression.hpp"

#include "db/catalog.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <locale>
#include <sstream>
#include <utility>

#include "io/numeric.hpp"
#include "io/vector_text.hpp"
#include "sql/vector_ops.hpp"

namespace stratum::detail {
namespace {

using enum DataType;
using enum Operation;
constexpr auto minimum_integer = std::numeric_limits<std::int64_t>::min();
constexpr auto maximum_integer = std::numeric_limits<std::int64_t>::max();

[[noreturn]] void semantic(const Expr& expression, std::string_view error) {
    throw Error(ErrorCode::sql_semantic,
                "SQL at byte " + std::to_string(expression.offset + 1) + ": " + std::string(error));
}

[[noreturn]] void arithmetic(std::string_view error) {
    throw Error(ErrorCode::arithmetic, std::string(error));
}

bool numeric(DataType type) { return type == int64 || type == double_precision; }
bool numeric_or_unknown(std::optional<DataType> type) { return !type || numeric(*type); }

constexpr std::array operators{
    std::pair{"*", multiply},
    std::pair{"/", divide},
    std::pair{"%", modulo},
    std::pair{"||", concat},
    std::pair{"=", equal},
    std::pair{"!=", not_equal},
    std::pair{"<>", not_equal},
    std::pair{"<", less},
    std::pair{"<=", less_equal},
    std::pair{">", greater},
    std::pair{">=", greater_equal},
    std::pair{"and", and_},
    std::pair{"or", or_},
    std::pair{"not", not_},
    std::pair{"is null", is_null},
    std::pair{"is not null", is_not_null},
    std::pair{"like", like},
    std::pair{"in", in},
    std::pair{"between", between},
    std::pair{"count", count},
    std::pair{"sum", sum},
    std::pair{"avg", avg},
    std::pair{"min", min},
    std::pair{"max", max},
    std::pair{"abs", abs},
    std::pair{"lower", lower},
    std::pair{"upper", upper},
    std::pair{"length", length},
    std::pair{"coalesce", coalesce},
    std::pair{"case", case_},
    std::pair{"cast", cast},
};

constexpr std::array vector_functions{
    std::pair{"vector", make_vector},
    std::pair{"array_value", make_vector},
    std::pair{"vector_dims", vector_dims},
    std::pair{"vector_normalize", vector_normalize},
    std::pair{"vector_l2_distance", vector_l2},
    std::pair{"array_distance", vector_l2},
    std::pair{"vector_cosine_distance", vector_cosine_distance},
    std::pair{"array_cosine_distance", vector_cosine_distance},
    std::pair{"vector_cosine_similarity", vector_cosine_similarity},
    std::pair{"array_cosine_similarity", vector_cosine_similarity},
    std::pair{"vector_dot", vector_dot},
    std::pair{"array_inner_product", vector_dot},
    std::pair{"array_negative_inner_product", vector_negative_dot},
};

bool vector_function(Operation op) { return op >= make_vector && op <= vector_negative_dot; }

Operation operation_for(const Expr& expr) {
    if (expr.text == "+")
        return expr.kind == ExprKind::unary ? positive : add;
    if (expr.text == "-")
        return expr.kind == ExprKind::unary ? negative : subtract;
    if (expr.kind == ExprKind::call)
        for (const auto& [text, op] : vector_functions)
            if (expr.text == text)
                return op;
    for (const auto& [text, op] : operators) {
        if (expr.text == text &&
            (expr.kind != ExprKind::call || op == count || op == sum || op == avg || op == min ||
             op == max || op == abs || op == lower || op == upper || op == length ||
             op == coalesce || op == case_ || op == cast))
            return op;
    }
    semantic(expr, "unknown function '" + expr.text + "'");
}

bool is_aggregate(Operation op) {
    return op == count || op == sum || op == avg || op == min || op == max;
}

std::size_t column_slot(const Expr& expression, std::span<const Field> fields) {
    std::optional<std::size_t> found;
    for (std::size_t index = 0; index < fields.size(); ++index) {
        const auto& field = fields[index];
        if (field.name == expression.text &&
            (expression.qualifier.empty() || expression.qualifier == field.qualifier)) {
            if (found) {
                semantic(expression, "ambiguous column '" + expression.text + "'");
            }
            found = index;
        }
    }
    if (!found) {
        const auto reference = expression.qualifier.empty()
                                   ? expression.text
                                   : expression.qualifier + "." + expression.text;
        semantic(expression, "unknown column '" + reference + "'");
    }
    return *found;
}

void require_type(const Expr& expr, DataType expected) {
    if (expr.type && *expr.type != expected) {
        semantic(expr, "expected " + std::string(type_name(expected)));
    }
}

void require_numeric(const Expr& expr) {
    if (!numeric_or_unknown(expr.type)) {
        semantic(expr, "expected a numeric expression");
    }
}

void require_comparable(const Expr& lhs, const Expr& rhs) {
    if (lhs.type && rhs.type && lhs.type != rhs.type &&
        !(numeric(*lhs.type) && numeric(*rhs.type))) {
        semantic(rhs, "cannot compare " + std::string(type_name(*lhs.type)) + " with " +
                          std::string(type_name(*rhs.type)));
    }
}

std::optional<DataType> infer_operation(const Expr& expr) {
    const auto& args = expr.args;
    switch (expr.operation) {
    case is_null:
    case is_not_null:
        return boolean;
    case not_:
    case and_:
    case or_:
        for (const auto& arg : args)
            require_type(arg, boolean);
        return boolean;
    case equal:
    case not_equal:
    case less:
    case less_equal:
    case greater:
    case greater_equal:
    case between:
    case in:
        for (std::size_t index = 1; index < args.size(); ++index) {
            require_comparable(args[0], args[index]);
        }
        return boolean;
    case like:
    case concat:
        for (const auto& arg : args)
            require_type(arg, string);
        return expr.operation == like ? boolean : string;
    case modulo:
        for (const auto& arg : args)
            require_type(arg, int64);
        return int64;
    case positive:
    case negative:
    case add:
    case subtract:
    case multiply:
    case divide:
    case abs: {
        for (const auto& arg : args)
            require_numeric(arg);
        if (std::ranges::any_of(args,
                                [](const Expr& arg) { return arg.type == double_precision; })) {
            return double_precision;
        }
        if (std::ranges::all_of(args, [](const Expr& arg) { return arg.type == int64; })) {
            return int64;
        }
        return std::nullopt;
    }
    case lower:
    case upper:
    case length:
        require_type(args[0], string);
        return expr.operation == length ? int64 : string;
    case cast:
        return expr.type;
    case make_vector:
        for (const auto& arg : args)
            require_numeric(arg);
        return vector;
    case vector_dims:
    case vector_normalize:
    case vector_l2:
    case vector_cosine_distance:
    case vector_cosine_similarity:
    case vector_dot:
    case vector_negative_dot:
        for (const auto& arg : args)
            require_type(arg, vector);
        if (expr.operation == vector_dims)
            return int64;
        return expr.operation == vector_normalize ? vector : double_precision;
    case coalesce:
    case case_: {
        std::optional<DataType> common;
        bool unknown = false;
        for (std::size_t index = 0; index < args.size(); ++index) {
            const auto& arg = args[index];
            if (expr.operation == case_ && index + 1 < args.size() && index % 2 == 0) {
                require_type(arg, boolean);
                continue;
            }
            if (!arg.type) {
                unknown = unknown || arg.kind != ExprKind::literal;
            } else if (common && common != arg.type) {
                unknown = true;
            } else {
                common = arg.type;
            }
        }
        return unknown ? std::nullopt : common;
    }
    default:
        semantic(expr, "invalid expression");
    }
}

Aggregate aggregate_input(const Expr& expr, std::span<Expr> arguments, std::span<const Field> fields,
                          std::vector<Aggregate>* inner = nullptr) {
    if (arguments.size() != 1 + static_cast<std::size_t>(expr.filtered)) {
        semantic(expr, "aggregate '" + expr.text + "' requires one argument");
    }
    Aggregate aggregate{expr.operation, {}, {}, {}, expr.distinct};
    if (expr.filtered) {
        auto& filter = arguments.back();
        bind_expression(filter, fields, inner);
        require_boolean(filter);
        aggregate.filter = std::move(filter);
    }
    auto& input = arguments.front();
    if (input.kind == ExprKind::star) {
        if (expr.operation != count || !input.qualifier.empty() || expr.distinct) {
            semantic(input, "only COUNT(*) accepts a wildcard");
        }
    } else {
        bind_expression(input, fields, inner);
        if (expr.operation == sum || expr.operation == avg) {
            require_numeric(input);
        }
        aggregate.type = input.type;
        aggregate.input = std::move(input);
    }
    if (expr.operation == count)
        aggregate.type = int64;
    if (expr.operation == avg)
        aggregate.type = double_precision;
    return aggregate;
}

void bind_aggregate(Expr& expr, std::span<const Field> fields, std::vector<Aggregate>* aggregates) {
    if (aggregates == nullptr)
        semantic(expr, "aggregate '" + expr.text + "' is unavailable here or is nested");
    auto aggregate = aggregate_input(expr, expr.args, fields);
    expr.type = aggregate.type;
    expr.kind = ExprKind::aggregate_slot;
    expr.args.clear();

    for (std::size_t index = 0; index < aggregates->size(); ++index) {
        const auto& existing = (*aggregates)[index];
        if (existing.operation == aggregate.operation && existing.distinct == aggregate.distinct &&
            existing.input.has_value() == aggregate.input.has_value() &&
            (!existing.input || same_expression(*existing.input, *aggregate.input)) &&
            existing.filter.has_value() == aggregate.filter.has_value() &&
            (!existing.filter || same_expression(*existing.filter, *aggregate.filter))) {
            expr.slot = index;
            return;
        }
    }
    expr.slot = aggregates->size();
    aggregates->push_back(std::move(aggregate));
}

Value flag(bool state) { return state ? Boolean::true_value : Boolean::false_value; }

std::optional<bool> truth(const Value& value) {
    if (stratum::is_null(value))
        return std::nullopt;
    if (const auto* boolean_value = std::get_if<Boolean>(&value)) {
        return *boolean_value == Boolean::true_value;
    }
    throw Error(ErrorCode::sql_semantic, "predicate requires a Boolean value");
}

double as_double(const Value& value) {
    if (const auto* number = std::get_if<double>(&value))
        return *number;
    if (const auto* whole = std::get_if<std::int64_t>(&value))
        return static_cast<double>(*whole);
    throw Error(ErrorCode::sql_semantic, "arithmetic requires numeric values");
}

Value finite(double value) {
    if (!std::isfinite(value))
        arithmetic("floating-point result is out of range");
    return value;
}

std::int64_t checked_subtract(std::int64_t lhs, std::int64_t rhs) {
    if ((rhs > 0 && lhs < minimum_integer + rhs) || (rhs < 0 && lhs > maximum_integer + rhs))
        arithmetic("INT64 subtraction overflow");
    return lhs - rhs;
}

std::int64_t checked_multiply(std::int64_t lhs, std::int64_t rhs) {
    if (lhs > 0) {
        if ((rhs > 0 && lhs > maximum_integer / rhs) || (rhs < 0 && rhs < minimum_integer / lhs))
            arithmetic("INT64 multiplication overflow");
    } else if (lhs < 0) {
        if ((rhs > 0 && lhs < minimum_integer / rhs) || (rhs < 0 && lhs < maximum_integer / rhs))
            arithmetic("INT64 multiplication overflow");
    }
    return lhs * rhs;
}

std::strong_ordering compare_integer_double(std::int64_t integer, double real) {
    constexpr double limit = 0x1p63;
    if (real >= limit)
        return std::strong_ordering::less;
    if (real < -limit)
        return std::strong_ordering::greater;
    const auto truncated = static_cast<std::int64_t>(real);
    const auto order = integer <=> truncated;
    if (order != 0)
        return order;
    const auto integral = static_cast<double>(truncated);
    if (real > integral)
        return std::strong_ordering::less;
    if (real < integral)
        return std::strong_ordering::greater;
    return std::strong_ordering::equal;
}

std::strong_ordering reverse(std::strong_ordering order) {
    if (order < 0)
        return std::strong_ordering::greater;
    if (order > 0)
        return std::strong_ordering::less;
    return order;
}

const std::string& as_string(const Value& value) {
    if (const auto* text = std::get_if<std::string>(&value))
        return *text;
    throw Error(ErrorCode::sql_semantic, "text operation requires strings");
}

bool wildcard(std::string_view input, std::string_view pattern) {
    std::size_t i = 0;
    std::size_t p = 0;
    std::size_t star = std::string_view::npos;
    std::size_t retry = 0;
    while (i < input.size()) {
        if (p < pattern.size() && pattern[p] == '%') {
            star = p++;
            retry = i;
        } else if (p < pattern.size() && (pattern[p] == '_' || pattern[p] == input[i])) {
            ++p;
            ++i;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            i = ++retry;
        } else {
            return false;
        }
    }
    return pattern.find_first_not_of('%', p) == std::string_view::npos;
}

Value numeric_binary(Operation op, const Value& lhs, const Value& rhs) {
    const auto* a = std::get_if<std::int64_t>(&lhs);
    const auto* b = std::get_if<std::int64_t>(&rhs);
    if (a != nullptr && b != nullptr) {
        switch (op) {
        case add:
            return checked_add(*a, *b);
        case subtract:
            return checked_subtract(*a, *b);
        case multiply:
            return checked_multiply(*a, *b);
        case divide:
            if (*b == 0)
                arithmetic("division by zero");
            if (*a == minimum_integer && *b == -1)
                arithmetic("INT64 division overflow");
            return *a / *b;
        case modulo:
            if (*b == 0)
                arithmetic("modulo by zero");
            if (*b == -1)
                return std::int64_t{0};
            return *a % *b;
        default:
            break;
        }
    }
    const auto x = as_double(lhs);
    const auto y = as_double(rhs);
    switch (op) {
    case add:
        return finite(x + y);
    case subtract:
        return finite(x - y);
    case multiply:
        return finite(x * y);
    case divide:
        if (y == 0)
            arithmetic("division by zero");
        return finite(x / y);
    default:
        throw Error(ErrorCode::sql_semantic, "modulo requires INT64 operands");
    }
}

Value logical(Operation op, const Value& left, const Expr& right, const Row& row) {
    const auto lhs = truth(left);
    const bool decisive = op == or_;
    if (lhs == decisive)
        return flag(decisive);
    const auto rhs = truth(evaluate(right, row));
    if (rhs == decisive)
        return flag(decisive);
    if (!lhs || !rhs)
        return {};
    return flag(!decisive);
}

Value evaluate_binary(const Expr& expr, const Row& row) {
    const auto op = expr.operation;
    const auto lhs = evaluate(expr.args[0], row);
    if (op == and_ || op == or_)
        return logical(op, lhs, expr.args[1], row);
    if (stratum::is_null(lhs))
        return {};
    if (op == in) {
        bool unknown = false;
        for (std::size_t index = 1; index < expr.args.size(); ++index) {
            const auto candidate = evaluate(expr.args[index], row);
            if (stratum::is_null(candidate))
                unknown = true;
            else if (compare(lhs, candidate) == 0)
                return Boolean::true_value;
        }
        return unknown ? Value{} : Value(Boolean::false_value);
    }
    const auto rhs = evaluate(expr.args[1], row);
    if (op == between) {
        if (!stratum::is_null(rhs) && compare(lhs, rhs) < 0)
            return Boolean::false_value;
        const auto high = evaluate(expr.args[2], row);
        if (!stratum::is_null(high) && compare(lhs, high) > 0)
            return Boolean::false_value;
        if (stratum::is_null(rhs) || stratum::is_null(high))
            return {};
        return Boolean::true_value;
    }
    if (stratum::is_null(rhs))
        return {};
    switch (op) {
    case concat:
        return as_string(lhs) + as_string(rhs);
    case like:
        return flag(wildcard(as_string(lhs), as_string(rhs)));
    case equal:
        return flag(compare(lhs, rhs) == 0);
    case not_equal:
        return flag(compare(lhs, rhs) != 0);
    case less:
        return flag(compare(lhs, rhs) < 0);
    case less_equal:
        return flag(compare(lhs, rhs) <= 0);
    case greater:
        return flag(compare(lhs, rhs) > 0);
    case greater_equal:
        return flag(compare(lhs, rhs) >= 0);
    default:
        return numeric_binary(op, lhs, rhs);
    }
}

Value evaluate_unary(Operation op, Value value) {
    if (op == is_null || op == is_not_null) {
        return flag(stratum::is_null(value) == (op == is_null));
    }
    if (stratum::is_null(value))
        return {};
    if (op == not_)
        return flag(!truth(value).value());
    if (const auto* integer = std::get_if<std::int64_t>(&value)) {
        if (op == negative || (op == abs && *integer < 0))
            return checked_subtract(0, *integer);
        return value;
    }
    const auto number = as_double(value);
    if (op == negative)
        return -number;
    if (op == abs)
        return std::abs(number);
    return value;
}

Value cast_value(Value value, DataType target, std::size_t dimensions) {
    if (target == vector) {
        if (const auto* text = std::get_if<std::string>(&value)) {
            auto parsed = parse_vector_text(*text);
            if (!parsed)
                throw Error(ErrorCode::invalid_value,
                            "expected a bracketed array of finite numbers");
            value = std::move(*parsed);
        }
        if (const auto* embedding = std::get_if<DenseVector>(&value)) {
            if (dimensions != 0 && embedding->elements().size() != dimensions)
                throw Error(ErrorCode::invalid_value, "wrong vector dimensions in CAST");
            return value;
        }
        throw Error(ErrorCode::invalid_value, "could not CAST value to vector");
    }
    if (value_type(value) == target)
        return value;
    if (target == string) {
        if (const auto* whole = std::get_if<std::int64_t>(&value))
            return std::to_string(*whole);
        if (const auto* boolean_value = std::get_if<Boolean>(&value)) {
            return std::string(*boolean_value == Boolean::true_value ? "true" : "false");
        }
        if (const auto* embedding = std::get_if<DenseVector>(&value))
            return format_vector(*embedding);
        std::ostringstream result;
        result.imbue(std::locale::classic());
        result << std::setprecision(std::numeric_limits<double>::max_digits10)
               << std::get<double>(value);
        return result.str();
    }
    if (const auto* text = std::get_if<std::string>(&value)) {
        if (target == int64) {
            std::int64_t number{};
            if (decimal_integer(*text, number) == std::errc{})
                return number;
        } else if (target == double_precision) {
            if (const auto number = decimal_double(*text))
                return *number;
        } else if (*text == "true" || *text == "1") {
            return Boolean::true_value;
        } else if (*text == "false" || *text == "0") {
            return Boolean::false_value;
        }
    } else if (const auto* whole = std::get_if<std::int64_t>(&value)) {
        if (target == double_precision)
            return static_cast<double>(*whole);
        if (*whole == 0 || *whole == 1)
            return flag(*whole == 1);
    } else if (const auto* real = std::get_if<double>(&value)) {
        if (target == int64 && *real >= -0x1p63 && *real < 0x1p63) {
            return static_cast<std::int64_t>(*real);
        }
        if (target == boolean && (*real == 0 || *real == 1))
            return flag(*real == 1);
    } else if (const auto* boolean_value = std::get_if<Boolean>(&value)) {
        if (target == int64)
            return std::int64_t{*boolean_value == Boolean::true_value};
        if (target == double_precision)
            return *boolean_value == Boolean::true_value ? 1.0 : 0.0;
    }
    throw Error(ErrorCode::invalid_value,
                "could not CAST value to " + std::string(type_name(target)));
}

Value construct_vector(const Expr& expr, const Row& row) {
    std::vector<double> elements;
    elements.reserve(expr.args.size());
    for (const auto& arg : expr.args) {
        const auto item = evaluate(arg, row);
        if (stratum::is_null(item))
            throw Error(ErrorCode::invalid_value, "vector elements cannot be NULL");
        elements.push_back(as_double(item));
    }
    return DenseVector(std::move(elements));
}

const DenseVector& embedding(const Value& value) {
    if (const auto* result = std::get_if<DenseVector>(&value))
        return *result;
    throw Error(ErrorCode::invalid_value, "expected a vector");
}

Value evaluate_call(const Expr& expr, const Row& row) {
    const auto op = expr.operation;
    if (op == make_vector) {
        if (!stratum::is_null(expr.literal))
            return expr.literal;
        return construct_vector(expr, row);
    }
    if (op == coalesce) {
        for (const auto& arg : expr.args) {
            auto value = evaluate(arg, row);
            if (!stratum::is_null(value))
                return value;
        }
        return {};
    }
    if (op == case_) {
        for (std::size_t index = 0; index + 1 < expr.args.size(); index += 2) {
            if (matches(expr.args[index], row))
                return evaluate(expr.args[index + 1], row);
        }
        return evaluate(expr.args.back(), row);
    }
    auto value = evaluate(expr.args[0], row);
    if (stratum::is_null(value))
        return {};
    if (op == cast)
        return cast_value(std::move(value), *expr.type, expr.dimensions);
    if (vector_function(op)) {
        const auto& first = embedding(value);
        if (expr.args.size() == 1)
            return vector_operation(op, first);
        const auto other = evaluate(expr.args[1], row);
        return stratum::is_null(other) ? Value{} : vector_operation(op, first, embedding(other));
    }
    if (op == abs)
        return evaluate_unary(op, std::move(value));
    const auto& source = as_string(value);
    if (op == length)
        return static_cast<std::int64_t>(source.size());
    auto text = std::move(std::get<std::string>(value));
    for (auto& ch : text) {
        if (op == lower && ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch + ('a' - 'A'));
        if (op == upper && ch >= 'a' && ch <= 'z')
            ch = static_cast<char>(ch - ('a' - 'A'));
    }
    return text;
}

} // namespace

std::int64_t checked_add(std::int64_t lhs, std::int64_t rhs) {
    if ((rhs > 0 && lhs > maximum_integer - rhs) || (rhs < 0 && lhs < minimum_integer - rhs))
        arithmetic("INT64 addition overflow");
    return lhs + rhs;
}

namespace {

void bind_window(Expr& expr, std::span<const Field> fields, std::vector<Aggregate>* aggregates,
                 std::vector<Window>* windows) {
    if (!windows)
        semantic(expr, "windows can appear in the SELECT list, QUALIFY, or ORDER BY");
    if (expr.distinct)
        semantic(expr, "DISTINCT window functions are unsupported");
    using enum FrameBoundary;
    const auto& frame = expr.window_frame;
    if (frame.first.kind == unbounded_following || frame.last.kind == unbounded_preceding ||
        frame.first.kind > frame.last.kind)
        semantic(expr, "invalid window frame boundaries");
    if (frame.unit == FrameUnit::range &&
        (frame.first.kind == preceding || frame.first.kind == following ||
         frame.last.kind == preceding || frame.last.kind == following))
        semantic(expr, "RANGE window frames support CURRENT ROW and UNBOUNDED boundaries");

    WindowFunction function;
    if (expr.text == "row_number")
        function = WindowFunction::row_number;
    else if (expr.text == "rank")
        function = WindowFunction::rank;
    else if (expr.text == "dense_rank")
        function = WindowFunction::dense_rank;
    else if (expr.text == "first_value")
        function = WindowFunction::first_value;
    else if (expr.text == "last_value")
        function = WindowFunction::last_value;
    else {
        expr.operation = operation_for(expr);
        if (!is_aggregate(expr.operation))
            semantic(expr, "unsupported window function '" + expr.text + "'");
        function = WindowFunction::aggregate;
    }

    const auto arguments = std::span(expr.args).first(expr.window_arguments);
    auto keys = std::span(expr.args).subspan(expr.window_arguments);
    std::optional<Expr> input;
    std::optional<Expr> filter;
    std::optional<DataType> type = int64;
    if (expr.filtered && function != WindowFunction::aggregate)
        semantic(expr, "FILTER requires an aggregate");
    if (function == WindowFunction::aggregate) {
        auto aggregate = aggregate_input(expr, arguments, fields, aggregates);
        input = std::move(aggregate.input);
        filter = std::move(aggregate.filter);
        type = aggregate.type;
    } else if (function == WindowFunction::first_value || function == WindowFunction::last_value) {
        if (arguments.size() != 1)
            semantic(expr, "window function '" + expr.text + "' requires one argument");
        bind_expression(arguments.front(), fields, aggregates);
        type = arguments.front().type;
        input = std::move(arguments.front());
    } else if (!arguments.empty()) {
        semantic(expr, "ranking window functions take no arguments");
    }
    for (auto& key : keys)
        bind_expression(key, fields, aggregates);
    std::vector<Expr> bound_keys(std::make_move_iterator(keys.begin()),
                                 std::make_move_iterator(keys.end()));
    expr.kind = ExprKind::window_slot;
    expr.type = type;
    expr.slot = windows->size();
    windows->push_back({function, std::move(bound_keys), expr.partition_keys,
                        std::move(expr.window_order), frame, std::move(input), std::move(filter),
                        expr.operation, type});
    expr.args.clear();
}

} // namespace

void bind_expression(Expr& expr, std::span<const Field> fields, std::vector<Aggregate>* aggregates,
                     std::vector<Window>* windows) {
    switch (expr.kind) {
    case ExprKind::literal:
        expr.type = value_type(expr.literal);
        return;
    case ExprKind::column:
        expr.slot = column_slot(expr, fields);
        expr.type = fields[expr.slot].type;
        expr.kind = ExprKind::column_slot;
        return;
    case ExprKind::projection_slot:
    case ExprKind::outer_column:
        return;
    case ExprKind::window:
        bind_window(expr, fields, aggregates, windows);
        return;
    case ExprKind::subquery: {
        if (!expr.subquery->evaluate)
            semantic(expr, "expression subqueries are available in SELECT queries");
        expr.type = expr.subquery->kind == SubqueryKind::scalar ? expr.subquery->value_type
                                                               : boolean;
        if (expr.subquery->kind == SubqueryKind::membership) {
            bind_expression(expr.args.front(), fields, aggregates, windows);
            Expr returned;
            returned.type = expr.subquery->value_type;
            require_comparable(expr.args.front(), returned);
        }
        return;
    }
    case ExprKind::star:
        semantic(expr, "wildcard is only valid in a SELECT list or COUNT(*)");
    case ExprKind::unary:
    case ExprKind::binary:
    case ExprKind::call:
        break;
    default:
        semantic(expr, "expression is already bound");
    }

    expr.operation = operation_for(expr);
    if (expr.kind == ExprKind::call && is_aggregate(expr.operation)) {
        bind_aggregate(expr, fields, aggregates);
        return;
    }
    if (expr.distinct)
        semantic(expr, "DISTINCT here requires an aggregate");
    if (expr.filtered)
        semantic(expr, "FILTER requires an aggregate");
    if (expr.kind == ExprKind::call && expr.operation != case_) {
        const auto arity = expr.args.size();
        bool valid = arity == 1;
        switch (expr.operation) {
        case coalesce:
            valid = arity > 0;
            break;
        case make_vector:
            valid = arity > 0 && arity <= max_vector_dimensions;
            break;
        case vector_l2:
        case vector_cosine_distance:
        case vector_cosine_similarity:
        case vector_dot:
        case vector_negative_dot:
            valid = arity == 2;
            break;
        default:
            break;
        }
        if (!valid)
            semantic(expr, "incorrect argument count for '" + expr.text + "'");
    }
    for (auto& child : expr.args)
        bind_expression(child, fields, aggregates, windows);
    expr.type = infer_operation(expr);
    if (expr.operation == make_vector && std::ranges::all_of(expr.args, [](const Expr& argument) {
            return argument.kind == ExprKind::literal && argument.type.has_value();
        })) {
        expr.literal = construct_vector(expr, {});
    }
}

void require_boolean(const Expr& expression) { require_type(expression, boolean); }

bool same_expression(const Expr& lhs, const Expr& rhs) {
    if (lhs.kind != rhs.kind || lhs.args.size() != rhs.args.size())
        return false;
    switch (lhs.kind) {
    case ExprKind::literal:
        return lhs.literal == rhs.literal;
    case ExprKind::column_slot:
    case ExprKind::group_slot:
    case ExprKind::aggregate_slot:
    case ExprKind::window_slot:
    case ExprKind::projection_slot:
        return lhs.slot == rhs.slot;
    case ExprKind::unary:
    case ExprKind::binary:
    case ExprKind::call:
        return lhs.operation == rhs.operation &&
               (lhs.operation != cast ||
                (lhs.type == rhs.type && lhs.dimensions == rhs.dimensions)) &&
               std::ranges::equal(lhs.args, rhs.args, same_expression);
    default:
        return false;
    }
}

void bind_grouped(Expr& expr, std::span<const Expr> grouping) {
    for (std::size_t index = 0; index < grouping.size(); ++index) {
        if (same_expression(expr, grouping[index])) {
            expr.kind = ExprKind::group_slot;
            expr.slot = index;
            expr.args.clear();
            return;
        }
    }
    if (expr.kind == ExprKind::column_slot) {
        semantic(expr, "column '" + expr.text + "' must appear in GROUP BY or an aggregate");
    }
    for (auto& child : expr.args)
        bind_grouped(child, grouping);
}

Value Field::read(std::size_t row) const {
    if (row == missing_row)
        return {};
    if (scan)
        return scan->value(index, row);
    return column ? column->value_at(row) : (*materialized)[row][index];
}

Value Row::read(std::size_t slot) const {
    const auto& field = fields[slot];
    const auto index = positions[field.source];
    return field.read(index);
}

Value evaluate(const Expr& expr, const Row& row) {
    switch (expr.kind) {
    case ExprKind::literal:
        return expr.literal;
    case ExprKind::column_slot:
        return row.read(expr.slot);
    case ExprKind::group_slot:
        return row.grouping[expr.slot];
    case ExprKind::aggregate_slot:
        return row.aggregates[expr.slot];
    case ExprKind::window_slot:
        return row.windows[expr.slot];
    case ExprKind::subquery:
        if (expr.subquery->kind == SubqueryKind::membership) {
            const auto searched = evaluate(expr.args.front(), row);
            return expr.subquery->evaluate(&searched, row);
        }
        return expr.subquery->evaluate(nullptr, row);
    case ExprKind::outer_column:
        return (*expr.outer_value)();
    case ExprKind::projection_slot:
        return row.projected[expr.slot];
    case ExprKind::unary:
        return evaluate_unary(expr.operation, evaluate(expr.args[0], row));
    case ExprKind::binary:
        return evaluate_binary(expr, row);
    case ExprKind::call:
        return evaluate_call(expr, row);
    default:
        semantic(expr, "unbound expression");
    }
}

bool matches(const Expr& expr, const Row& row) {
    return truth(evaluate(expr, row)).value_or(false);
}

std::strong_ordering compare(const Value& lhs, const Value& rhs) {
    if (const auto* integer = std::get_if<std::int64_t>(&lhs)) {
        if (const auto* other = std::get_if<std::int64_t>(&rhs))
            return *integer <=> *other;
        if (const auto* real = std::get_if<double>(&rhs))
            return compare_integer_double(*integer, *real);
    } else if (const auto* real = std::get_if<double>(&lhs)) {
        if (const auto* other = std::get_if<double>(&rhs)) {
            if (*real < *other)
                return std::strong_ordering::less;
            if (*real > *other)
                return std::strong_ordering::greater;
            return std::strong_ordering::equal;
        }
        if (const auto* rhs_integer = std::get_if<std::int64_t>(&rhs)) {
            return reverse(compare_integer_double(*rhs_integer, *real));
        }
    } else if (const auto* text = std::get_if<std::string>(&lhs)) {
        if (const auto* other = std::get_if<std::string>(&rhs))
            return *text <=> *other;
    } else if (const auto* left_vector = std::get_if<DenseVector>(&lhs)) {
        if (const auto* right_vector = std::get_if<DenseVector>(&rhs))
            return *left_vector <=> *right_vector;
    } else if (const auto* boolean_value = std::get_if<Boolean>(&lhs)) {
        if (const auto* other = std::get_if<Boolean>(&rhs))
            return *boolean_value <=> *other;
    }
    throw Error(ErrorCode::sql_semantic, "cannot compare values of incompatible types");
}

std::strong_ordering compare_order(const Value& lhs, const Value& rhs, bool descending,
                                   bool nulls_first) {
    const auto lhs_null = stratum::is_null(lhs);
    const auto rhs_null = stratum::is_null(rhs);
    if (lhs_null || rhs_null) {
        if (lhs_null == rhs_null)
            return std::strong_ordering::equal;
        return lhs_null == nulls_first ? std::strong_ordering::less : std::strong_ordering::greater;
    }
    return descending ? compare(rhs, lhs) : compare(lhs, rhs);
}

std::size_t ValueHash::operator()(const Value& value) const {
    return std::visit(
        []<typename T>(const T& item) -> std::size_t {
            if constexpr (std::same_as<T, double>) {
                if (item >= -0x1p63 && item < 0x1p63) {
                    const auto integer = static_cast<std::int64_t>(item);
                    if (static_cast<double>(integer) == item)
                        return std::hash<std::int64_t>{}(integer);
                }
            }
            if constexpr (std::same_as<T, DenseVector>) {
                std::size_t seed = item.elements().size();
                for (const auto element : item.elements())
                    seed ^= std::hash<double>{}(element) + std::size_t{0x9e3779b9} + (seed << 6) +
                            (seed >> 2);
                return seed;
            } else {
                return std::hash<T>{}(item);
            }
        },
        value);
}

bool ValueEqual::operator()(const Value& lhs, const Value& rhs) const {
    if (lhs.index() == rhs.index())
        return lhs == rhs;
    const auto lt = value_type(lhs);
    const auto rt = value_type(rhs);
    return lt && rt && numeric(*lt) && numeric(*rt) && compare(lhs, rhs) == 0;
}

std::size_t KeyHash::operator()(const std::vector<Value>& key) const {
    std::size_t seed = 0;
    for (const auto& value : key) {
        seed ^= ValueHash{}(value) + std::size_t{0x9e3779b9} + (seed << 6) + (seed >> 2);
    }
    return seed;
}

bool KeyEqual::operator()(const std::vector<Value>& lhs, const std::vector<Value>& rhs) const {
    return std::ranges::equal(lhs, rhs, ValueEqual{});
}

} // namespace stratum::detail
