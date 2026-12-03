#include "sql/select.hpp"

#include "sql/spill.hpp"
#include "sql/window.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace stratum::detail {
namespace {

using enum Operation;
using Key = std::vector<Value>;
using JoinIndex = std::unordered_map<Value, std::vector<std::size_t>, ValueHash, ValueEqual>;

[[noreturn]] void invalid(std::string message) {
    throw Error(ErrorCode::sql_semantic, std::move(message));
}

struct JoinPlan {
    std::optional<std::pair<std::size_t, std::size_t>> slots;
};

struct PreparedSelect;

struct Relation {
    std::string name;
    std::shared_ptr<TableScan> scan;
    std::shared_ptr<PreparedSelect> definition;
    std::vector<ResultColumn> columns;
    std::optional<QueryResult> materialized;

    [[nodiscard]] std::size_t row_count() const {
        return scan ? scan->row_count() : materialized->rows.size();
    }
};

using RelationPtr = std::shared_ptr<Relation>;
using Scope = std::map<std::string, RelationPtr, std::less<>>;

struct IndexedSearch {
    std::unique_ptr<VectorIndex> index;
    DenseVector needle;
    std::size_t probes;
    std::size_t covered_rows;
    std::size_t column_slot;

    [[nodiscard]] bool exact_scan() const {
        return probes == index->lists() || index->rows() > covered_rows;
    }
};

struct Plan {
    std::vector<RelationPtr> sources;
    std::vector<Field> fields;
    std::vector<JoinPlan> joins;
    std::vector<Aggregate> aggregates;
    std::vector<Window> windows;
    std::vector<bool> qualify_aliases;
    std::vector<bool> required;
    std::optional<IndexedSearch> indexed;
    std::vector<std::shared_ptr<PreparedSelect>> expression_queries;
    std::vector<std::size_t> correlated_fields;
    bool reads_outer_row = false;
};

struct PreparedSelect {
    Select query;
    Plan plan;
    std::vector<ResultColumn> columns;
    bool metadata_count = false;
    std::size_t depth = 1;
    std::unique_ptr<PreparedSelect> left;
    std::unique_ptr<PreparedSelect> right;
};

struct QueryContext {
    const Catalog& catalog;
    std::optional<std::size_t> max_scan_rows;
    Scope physical_tables;
    QueryMetrics metrics;
    const QueryOptions& options;
    std::optional<std::size_t> scan_memory;
    QueryResources resources;

    QueryContext(const Catalog& source, const QueryOptions& limits)
        : catalog(source), max_scan_rows(limits.max_scan_rows), options(limits),
          resources(limits, metrics) {}

    void visit_rows(std::size_t count) {
        const auto cap = max_scan_rows.value_or(std::numeric_limits<std::size_t>::max());
        if (count > cap - metrics.rows_scanned) {
            throw Error(ErrorCode::resource_limit, "query exceeded the row scan limit");
        }
        metrics.rows_scanned += count;
    }
};

bool is_join_key(const Expr& expr) {
    return expr.operation == equal && expr.args[0].kind == ExprKind::column_slot &&
           expr.args[1].kind == ExprKind::column_slot && expr.args[0].type && expr.args[1].type;
}

bool metadata_count_query(const Select& query);
struct OuterScope {
    std::vector<Field> fields;
    std::vector<bool> used;
    const Row* row = nullptr;
};

PreparedSelect prepare(Select query, const Scope& inherited, QueryContext& context,
                       const std::shared_ptr<OuterScope>& outer = {});
QueryResult run_select(PreparedSelect& prepared, QueryContext& context,
                       const QueryOptions& options);

void prepare_subqueries(Expr& expression, Plan& plan, const Scope& scope, QueryContext& context,
                        const std::shared_ptr<OuterScope>& outer);

RelationPtr derived(std::string name, Select query, const Scope& scope, QueryContext& context) {
    auto relation = std::make_shared<Relation>();
    relation->name = std::move(name);
    relation->definition =
        std::make_shared<PreparedSelect>(prepare(std::move(query), scope, context));
    relation->columns = relation->definition->columns;
    return relation;
}

RelationPtr resolve(Source& source, const Scope& scope, QueryContext& context) {
    if (source.query)
        return derived(source.alias, std::move(*source.query), scope, context);
    if (const auto local = scope.find(source.table); local != scope.end())
        return local->second;
    if (const auto physical = context.physical_tables.find(source.table);
        physical != context.physical_tables.end())
        return physical->second;
    auto relation = std::make_shared<Relation>();
    relation->name = source.table;
    relation->scan = context.catalog.open_scan(source.table);
    for (const auto& column : relation->scan->schema().columns()) {
        relation->columns.push_back({column.name, column.type});
    }
    context.physical_tables.emplace(source.table, relation);
    return relation;
}

void add_source(Plan& plan, Source& source, const Scope& scope, QueryContext& context) {
    const auto& alias = source.alias.empty() ? source.table : source.alias;
    for (const auto& field : plan.fields) {
        if (field.qualifier == alias) {
            invalid("duplicate source alias '" + alias + "'");
        }
    }
    auto relation = resolve(source, scope, context);
    const auto index = plan.sources.size();
    for (std::size_t column = 0; column < relation->columns.size(); ++column) {
        const auto& definition = relation->columns[column];
        plan.fields.push_back({definition.name, alias, index, column, definition.type});
    }
    plan.sources.push_back(std::move(relation));
}

Expr wildcard_field(const Field& field, std::size_t slot, std::size_t offset) {
    Expr expression;
    expression.kind = ExprKind::column_slot;
    expression.offset = offset;
    expression.text = field.name;
    expression.qualifier = field.qualifier;
    expression.slot = slot;
    expression.type = field.type;
    return expression;
}

std::string projection_name(const Projection& projection) {
    if (!projection.alias.empty())
        return projection.alias;
    const auto& expr = projection.expression;
    if (expr.kind == ExprKind::column_slot || expr.kind == ExprKind::aggregate_slot ||
        expr.kind == ExprKind::call || expr.kind == ExprKind::window_slot)
        return expr.text;
    return "expression";
}

void bind_projections(Select& query, Plan& plan) {
    std::vector<Projection> expanded;
    for (auto& projection : query.projections) {
        const auto& expr = projection.expression;
        if (expr.kind != ExprKind::star) {
            expanded.push_back(std::move(projection));
            continue;
        }
        if (!projection.alias.empty())
            invalid("a wildcard cannot have an output alias");
        const auto start = expanded.size();
        for (std::size_t slot = 0; slot < plan.fields.size(); ++slot) {
            const auto& field = plan.fields[slot];
            if (expr.qualifier.empty() || expr.qualifier == field.qualifier) {
                expanded.push_back({wildcard_field(field, slot, expr.offset), {}});
            }
        }
        if (expanded.size() == start)
            invalid("wildcard has no matching table");
    }
    query.projections = std::move(expanded);
    for (auto& projection : query.projections) {
        if (projection.expression.kind != ExprKind::column_slot) {
            bind_expression(projection.expression, plan.fields, &plan.aggregates, &plan.windows);
        }
        projection.alias = projection_name(projection);
    }
}

std::optional<std::size_t> order_projection(const Expr& expr, const Select& query) {
    if (expr.kind == ExprKind::literal) {
        if (const auto* ordinal = std::get_if<std::int64_t>(&expr.literal)) {
            if (*ordinal <= 0 || static_cast<std::uint64_t>(*ordinal) > query.projections.size()) {
                invalid("ORDER BY column position is out of range");
            }
            return static_cast<std::size_t>(*ordinal - 1);
        }
    }
    if (expr.kind == ExprKind::column && expr.qualifier.empty()) {
        std::optional<std::size_t> found;
        for (std::size_t index = 0; index < query.projections.size(); ++index) {
            if (expr.text == query.projections[index].alias) {
                if (found)
                    invalid("ambiguous ORDER BY output name '" + expr.text + "'");
                found = index;
            }
        }
        return found;
    }
    return std::nullopt;
}

void bind_order(Select& query, Plan& plan) {
    for (auto& order : query.order_by) {
        order.projection = order_projection(order.expression, query);
        if (!order.projection) {
            bind_expression(order.expression, plan.fields, &plan.aggregates, &plan.windows);
            for (std::size_t index = 0; index < query.projections.size(); ++index) {
                if (same_expression(order.expression, query.projections[index].expression)) {
                    order.projection = index;
                    break;
                }
            }
        }
        if (query.distinct && !order.projection) {
            invalid("ORDER BY for SELECT DISTINCT must reference an output column");
        }
    }
}

void resolve_qualify_aliases(Expr& expression, const Select& query, Plan& plan) {
    if (expression.kind == ExprKind::window)
        return; // Window specifications use the input row scope.
    if (expression.kind == ExprKind::column && expression.qualifier.empty() &&
        std::ranges::none_of(plan.fields,
                             [&](const auto& field) { return field.name == expression.text; })) {
        std::optional<std::size_t> alias;
        for (std::size_t index = 0; index < query.projections.size(); ++index) {
            if (query.projections[index].alias != expression.text)
                continue;
            if (alias)
                invalid("ambiguous QUALIFY alias '" + expression.text + "'");
            alias = index;
        }
        if (alias) {
            expression.kind = ExprKind::projection_slot;
            expression.slot = *alias;
            expression.type = query.projections[*alias].expression.type;
            plan.qualify_aliases[*alias] = true;
        }
    }
    for (auto& child : expression.args)
        resolve_qualify_aliases(child, query, plan);
}

Plan bind_select(Select& query, const Scope& scope, QueryContext& context,
                 const std::shared_ptr<OuterScope>& outer) {
    Plan plan;
    const auto prepare_nested = [&](Expr& expression) {
        prepare_subqueries(expression, plan, scope, context, outer);
    };
    if (query.from)
        add_source(plan, *query.from, scope, context);
    for (auto& join : query.joins) {
        const auto right = plan.sources.size();
        add_source(plan, join.source, scope, context);
        prepare_nested(join.on);
        bind_expression(join.on, plan.fields);
        require_boolean(join.on);

        JoinPlan joined;
        if (is_join_key(join.on)) {
            const auto left_slot = join.on.args[0].slot;
            const auto right_slot = join.on.args[1].slot;
            const auto left_source = plan.fields[left_slot].source;
            const auto right_source = plan.fields[right_slot].source;
            if (left_source < right && right_source == right)
                joined.slots = {left_slot, right_slot};
            if (right_source < right && left_source == right)
                joined.slots = {right_slot, left_slot};
        }
        plan.joins.push_back(std::move(joined));
    }
    if (query.where) {
        prepare_nested(*query.where);
        bind_expression(*query.where, plan.fields);
        require_boolean(*query.where);
    }
    for (auto& expression : query.group_by) {
        prepare_nested(expression);
        bind_expression(expression, plan.fields);
    }
    for (auto& projection : query.projections)
        prepare_nested(projection.expression);
    bind_projections(query, plan);
    if (query.having) {
        prepare_nested(*query.having);
        bind_expression(*query.having, plan.fields, &plan.aggregates);
        require_boolean(*query.having);
    }
    if (query.qualify) {
        prepare_nested(*query.qualify);
        plan.qualify_aliases.resize(query.projections.size());
        resolve_qualify_aliases(*query.qualify, query, plan);
        bind_expression(*query.qualify, plan.fields, &plan.aggregates, &plan.windows);
        require_boolean(*query.qualify);
        if (plan.windows.empty())
            invalid("QUALIFY requires a window in the SELECT list or predicate");
    }
    for (auto& order : query.order_by)
        prepare_nested(order.expression);
    bind_order(query, plan);
    if (!plan.aggregates.empty() || !query.group_by.empty()) {
        if (!plan.correlated_fields.empty())
            invalid("correlation to a grouped outer SELECT requires a derived table");
        for (auto& projection : query.projections) {
            bind_grouped(projection.expression, query.group_by);
        }
        if (query.having)
            bind_grouped(*query.having, query.group_by);
        if (query.qualify)
            bind_grouped(*query.qualify, query.group_by);
        for (auto& order : query.order_by) {
            if (!order.projection)
                bind_grouped(order.expression, query.group_by);
        }
        for (auto& window : plan.windows) {
            if (window.input)
                bind_grouped(*window.input, query.group_by);
            if (window.filter)
                bind_grouped(*window.filter, query.group_by);
            for (auto& key : window.keys)
                bind_grouped(key, query.group_by);
        }
    } else if (query.having) {
        invalid("HAVING requires grouping or an aggregate");
    }
    return plan;
}

void mark_fields(const Expr& expr, std::vector<bool>& required) {
    if (expr.kind == ExprKind::column_slot)
        required[expr.slot] = true;
    for (const auto& child : expr.args)
        mark_fields(child, required);
}

void mark_fields(const Select& query, Plan& plan) {
    plan.required.resize(plan.fields.size(), false);
    for (const auto slot : plan.correlated_fields)
        plan.required[slot] = true;
    const auto mark = [&](const Expr& expression) { mark_fields(expression, plan.required); };
    if (query.where)
        mark(*query.where);
    if (query.having)
        mark(*query.having);
    if (query.qualify)
        mark(*query.qualify);
    for (const auto& join : query.joins)
        mark(join.on);
    for (const auto& group : query.group_by)
        mark(group);
    for (const auto& projection : query.projections)
        mark(projection.expression);
    for (const auto& sort : query.order_by) {
        if (!sort.projection)
            mark(sort.expression);
    }
    for (const auto& aggregate : plan.aggregates) {
        if (aggregate.input)
            mark(*aggregate.input);
        if (aggregate.filter)
            mark(*aggregate.filter);
    }
    for (const auto& window : plan.windows) {
        if (window.input)
            mark(*window.input);
        if (window.filter)
            mark(*window.filter);
        for (const auto& key : window.keys)
            mark(key);
    }
}

std::optional<DataType> set_type(std::optional<DataType> left, std::optional<DataType> right) {
    if (!left)
        return right;
    if (!right || left == right)
        return left;
    using enum DataType;
    if ((left == int64 && right == double_precision) ||
        (left == double_precision && right == int64))
        return double_precision;
    invalid("set operation columns have incompatible types. Use CAST to choose a common type");
}

bool constant_expression(const Expr& expression) {
    switch (expression.kind) {
    case ExprKind::literal:
        return true;
    case ExprKind::unary:
    case ExprKind::binary:
    case ExprKind::call:
        return std::ranges::all_of(expression.args, constant_expression);
    default:
        return false;
    }
}

void bind_approximate(const Select& query, Plan& plan, QueryContext& context) {
    if (!query.approximate)
        return;
    if (plan.sources.size() != 1 || !plan.sources.front()->scan ||
        !plan.sources.front()->scan->segmented() || !plan.aggregates.empty() ||
        !query.group_by.empty() || !plan.windows.empty() || query.distinct || !query.limit ||
        *query.limit == 0 || query.order_by.empty())
        invalid("APPROXIMATE needs one persistent table, a vector ORDER BY, and a positive LIMIT");
    const auto& request = *query.approximate;
    const auto& source = *plan.sources.front();
    const auto& order = query.order_by.front();
    const auto& distance =
        order.projection ? query.projections[*order.projection].expression : order.expression;
    const bool cosine = distance.operation == vector_cosine_distance ||
                        distance.operation == vector_cosine_similarity;
    if ((!cosine && distance.operation != vector_l2) || distance.args.size() != 2 ||
        order.descending != (distance.operation == vector_cosine_similarity))
        invalid("the first APPROXIMATE order key must rank a supported distance or similarity");
    const auto* column = &distance.args[0];
    const auto* literal = &distance.args[1];
    if (literal->kind == ExprKind::column_slot)
        std::swap(column, literal);
    if (column->kind != ExprKind::column_slot || !constant_expression(*literal))
        invalid("APPROXIMATE requires a vector column and a constant query vector");
    auto index = context.catalog.open_index(request.index, context.resources.available());
    if (index->table() != source.name || index->column() != plan.fields[column->slot].name ||
        index->metric() != (cosine ? VectorMetric::cosine : VectorMetric::l2))
        invalid("vector index does not match the table, column, or metric");
    const auto covered = index->covered_rows(source.scan->segmented()->manifest());
    if (!covered)
        invalid("vector index is stale. Rebuild it with CREATE OR REPLACE INDEX");
    if (request.probes == 0 || request.probes > index->lists())
        invalid("IVF probes must be between 1 and the index list count");
    const auto key = evaluate(*literal);
    const auto* needle = std::get_if<DenseVector>(&key);
    if (!needle || needle->elements().size() != index->dimensions())
        invalid("query vector dimensions do not match the index");
    if (cosine && !std::ranges::any_of(needle->elements(), [](double value) { return value != 0; }))
        invalid("cosine index queries require a nonzero vector");
    context.resources.retain(index->memory());
    context.metrics.vector_index_bytes += index->bytes_read();
    plan.indexed.emplace(
        IndexedSearch{std::move(index), *needle, request.probes, *covered, column->slot});
}

PreparedSelect prepare(Select query, const Scope& inherited, QueryContext& context,
                       const std::shared_ptr<OuterScope>& outer) {
    auto scope = inherited;
    std::unordered_set<std::string> names;
    for (auto& common : query.common_tables) {
        if (!names.insert(common.name).second)
            invalid("duplicate common table '" + common.name + "'");
        auto relation = derived(common.name, std::move(*common.query), scope, context);
        if (!common.columns.empty()) {
            if (common.columns.size() != relation->columns.size()) {
                invalid("column list width does not match common table '" + common.name + "'");
            }
            std::unordered_set<std::string> aliases;
            for (std::size_t index = 0; index < common.columns.size(); ++index) {
                if (!aliases.insert(common.columns[index]).second) {
                    invalid("duplicate common table column '" + common.columns[index] + "'");
                }
                relation->columns[index].name = std::move(common.columns[index]);
            }
        }
        scope.insert_or_assign(common.name, std::move(relation));
    }
    query.common_tables.clear();

    if (query.combination) {
        auto& combination = *query.combination;
        auto left =
            std::make_unique<PreparedSelect>(prepare(std::move(*combination.left), scope, context));
        auto right = std::make_unique<PreparedSelect>(
            prepare(std::move(*combination.right), scope, context));
        combination.left.reset();
        combination.right.reset();
        auto columns = left->columns;
        if (columns.size() != right->columns.size())
            invalid("set operations require the same number of columns");
        for (std::size_t index = 0; index < columns.size(); ++index)
            columns[index].type = set_type(columns[index].type, right->columns[index].type);
        const auto depth = std::max(left->depth, right->depth) + 1;
        if (depth > 48)
            invalid("query depends on too many nested relations");
        return {std::move(query), {}, std::move(columns), false, depth, std::move(left),
                std::move(right)};
    }

    // Bind against headers first. A physical column is decoded only when execution needs it.
    const auto count_candidate = metadata_count_query(query);
    auto plan = bind_select(query, scope, context, outer);
    mark_fields(query, plan);
    bind_approximate(query, plan, context);
    const auto metadata_count = count_candidate && plan.sources.front()->scan != nullptr;
    std::vector<ResultColumn> columns;
    for (const auto& projection : query.projections) {
        columns.push_back({projection.alias, projection.expression.type});
    }
    std::size_t depth = 1;
    for (const auto& source : plan.sources) {
        if (source->definition)
            depth = std::max(depth, source->definition->depth + 1);
    }
    for (const auto& child : plan.expression_queries)
        depth = std::max(depth, child->depth + 1);
    if (depth > 48)
        invalid("query depends on too many nested relations");
    return {std::move(query), std::move(plan), std::move(columns), metadata_count, depth, {}, {}};
}

void bind_outer_column(Expr& expression, const Plan& plan, const std::shared_ptr<OuterScope>& outer) {
    const auto matches_name = [&](const Field& field) {
        return field.name == expression.text &&
               (expression.qualifier.empty() || field.qualifier == expression.qualifier);
    };
    if (std::ranges::any_of(plan.fields, [&](const auto& field) {
            return matches_name(field) ||
                   (!expression.qualifier.empty() && field.qualifier == expression.qualifier);
        }))
        return;
    std::optional<std::size_t> found;
    for (std::size_t slot = 0; slot < outer->fields.size(); ++slot) {
        if (!matches_name(outer->fields[slot]))
            continue;
        if (found)
            invalid("ambiguous outer column '" + expression.text + "'");
        found = slot;
    }
    if (!found)
        return;
    expression.kind = ExprKind::outer_column;
    expression.type = outer->fields[*found].type;
    outer->used[*found] = true;
    expression.outer_value = std::make_shared<std::function<Value()>>(
        [outer, slot = *found] { return outer->row->read(slot); });
}

void prepare_subqueries(Expr& expression, Plan& plan, const Scope& scope, QueryContext& context,
                        const std::shared_ptr<OuterScope>& outer) {
    for (auto& child : expression.args)
        prepare_subqueries(child, plan, scope, context, outer);
    if (outer && expression.kind == ExprKind::column)
        bind_outer_column(expression, plan, outer);
    if (expression.kind != ExprKind::subquery)
        return;
    auto& subquery = *expression.subquery;
    auto correlation = std::make_shared<OuterScope>(
        OuterScope{plan.fields, std::vector<bool>(plan.fields.size())});
    auto prepared = std::make_shared<PreparedSelect>(
        prepare(std::move(*subquery.query), scope, context, correlation));
    subquery.query.reset();
    const auto kind = subquery.kind;
    if (kind != SubqueryKind::exists) {
        if (prepared->columns.size() != 1)
            invalid("an expression subquery must return one column");
        subquery.value_type = prepared->columns.front().type;
    } else if (!prepared->query.combination && !prepared->query.distinct &&
               !prepared->query.approximate && !prepared->query.qualify &&
               prepared->plan.aggregates.empty() && prepared->plan.windows.empty()) {
        // The values returned by a simple EXISTS query do not affect its answer.
        prepared->query.limit = std::min<std::size_t>(prepared->query.limit.value_or(1), 1);
        prepared->query.order_by.clear();
        for (auto& item : prepared->query.projections)
            item.expression = Expr{};
        std::fill(prepared->plan.required.begin(), prepared->plan.required.end(), false);
        mark_fields(prepared->query, prepared->plan);
    }
    plan.expression_queries.push_back(prepared);
    for (std::size_t slot = 0; slot < correlation->used.size(); ++slot)
        if (correlation->used[slot])
            plan.correlated_fields.push_back(slot);
    prepared->plan.reads_outer_row = std::ranges::any_of(correlation->used, [](bool value) {
        return value;
    });
    if (prepared->plan.reads_outer_row) {
        if (!prepared->plan.expression_queries.empty() ||
            std::ranges::any_of(prepared->plan.sources,
                                [](const auto& source) { return source->definition != nullptr; }))
            invalid("correlated subqueries require direct table sources and no nested subqueries");
        subquery.evaluate = [&context, prepared = std::move(prepared), correlation, kind]
                                (const Value* needle, const Row& caller) -> Value {
            correlation->row = &caller;
            const auto prior_memory = context.resources.available();
            QueryOptions options;
            if (kind != SubqueryKind::membership)
                options.max_rows = 1;
            auto result = run_select(*prepared, context, options);
            correlation->row = nullptr;
            // These subplans cannot materialize and retain another query's output.
            if (context.resources.bounded())
                context.resources.release(prior_memory - context.resources.available());
            if (kind == SubqueryKind::exists)
                return result.rows.empty() ? Boolean::false_value : Boolean::true_value;
            if (kind == SubqueryKind::scalar) {
                if (result.truncated)
                    invalid("scalar subquery returned more than one row");
                return result.rows.empty() ? Value{} : std::move(result.rows.front().front());
            }
            if (result.rows.empty())
                return Boolean::false_value;
            if (stratum::is_null(*needle))
                return {};
            bool has_null = false;
            for (const auto& row : result.rows) {
                has_null |= stratum::is_null(row.front());
                if (ValueEqual{}(row.front(), *needle))
                    return Boolean::true_value;
            }
            return has_null ? Value{} : Value{Boolean::false_value};
        };
        return;
    }

    struct ValuePointerHash {
        std::size_t operator()(const Value* value) const { return ValueHash{}(*value); }
    };
    struct ValuePointerEqual {
        bool operator()(const Value* a, const Value* b) const { return ValueEqual{}(*a, *b); }
    };
    subquery.evaluate =
        [&context, prepared = std::move(prepared), kind, cached = std::optional<QueryResult>{},
         values = std::unordered_set<const Value*, ValuePointerHash, ValuePointerEqual>{},
         has_null = false](const Value* needle, const Row&) mutable -> Value {
        if (!cached) {
            QueryOptions result_options;
            if (kind != SubqueryKind::membership)
                result_options.max_rows = 1;
            cached.emplace(run_select(*prepared, context, result_options));
            if (kind == SubqueryKind::membership) {
                for (const auto& row : cached->rows) {
                    if (stratum::is_null(row.front()))
                        has_null = true;
                    else if (values.insert(&row.front()).second)
                        context.resources.retain(sizeof(const Value*) + 48);
                }
            }
        }
        const auto empty = cached->rows.empty();
        if (kind == SubqueryKind::exists)
            return empty ? Boolean::false_value : Boolean::true_value;
        if (kind == SubqueryKind::scalar) {
            if (cached->truncated)
                invalid("scalar subquery returned more than one row");
            return empty ? Value{} : cached->rows.front().front();
        }
        if (empty)
            return Boolean::false_value;
        if (stratum::is_null(*needle))
            return {};
        if (values.contains(needle))
            return Boolean::true_value;
        return has_null ? Value{} : Value{Boolean::false_value};
    };
}

std::string source_summary(const Plan& plan, std::size_t index) {
    const auto& source = *plan.sources[index];
    if (!source.scan)
        return source.name + " (materialized query)";
    std::size_t selected = 0;
    for (std::size_t slot = 0; slot < plan.fields.size(); ++slot) {
        if (plan.fields[slot].source == index && plan.required[slot])
            ++selected;
    }
    auto summary = source.name + " (" + std::to_string(source.scan->row_count()) + " rows, " +
                   std::to_string(selected) + "/" + std::to_string(source.columns.size()) +
                   " columns";
    if (const auto* segmented = source.scan->segmented())
        summary += ", " + std::to_string(segmented->manifest().blocks.size()) + " blocks";
    if (source.scan->on_disk() && !source.scan->projected_disk_reads() && selected > 0) {
        summary += ", legacy full payload read";
    }
    return summary + ")";
}

std::string_view join_name(JoinKind kind) {
    switch (kind) {
    case JoinKind::inner:
        return "Inner";
    case JoinKind::left:
        return "Left";
    case JoinKind::right:
        return "Right";
    case JoinKind::full:
        return "Full";
    case JoinKind::cross:
        return "Cross";
    }
    return "Unknown";
}

bool preserves_right(JoinKind kind) { return kind == JoinKind::right || kind == JoinKind::full; }

void describe_plan(const PreparedSelect& prepared, std::vector<std::vector<Value>>& rows,
                   std::unordered_set<const Relation*>& described, const std::string& indent) {
    const auto& query = prepared.query;
    const auto& plan = prepared.plan;
    const auto append = [&](const std::string& step) { rows.push_back({indent + step}); };
    if (query.combination) {
        const auto kind = query.combination->kind;
        const auto name = kind == SetKind::unite       ? "Union"
                          : kind == SetKind::intersect ? "Intersect"
                                                       : "Except";
        append(std::string(name) + (query.combination->all ? " all" : " distinct"));
        describe_plan(*prepared.left, rows, described, indent + "  ");
        describe_plan(*prepared.right, rows, described, indent + "  ");
        return;
    }
    for (const auto& source : plan.sources) {
        if (source->definition && described.insert(source.get()).second) {
            append("Materialize " + source->name);
            describe_plan(*source->definition, rows, described, indent + "  ");
        }
    }
    for (const auto& child : plan.expression_queries) {
        append("Evaluate expression subquery");
        describe_plan(*child, rows, described, indent + "  ");
    }
    if (prepared.metadata_count) {
        append("Count rows from table metadata");
    } else if (plan.indexed) {
        const auto& search = *plan.indexed;
        const auto remaining = plan.sources[0]->row_count() - search.covered_rows;
        std::string suffix = ")";
        if (search.exact_scan())
            suffix = ", exact scan)";
        else if (remaining != 0)
            suffix = ", " + std::to_string(remaining) + " appended rows scanned exactly)";
        append("IVF " + query.approximate->index + " (" + std::to_string(search.probes) + "/" +
               std::to_string(search.index->lists()) + " lists" + suffix);
    } else if (query.from) {
        append("Column scan " + source_summary(plan, 0));
    } else {
        append("Single constant row");
    }
    for (std::size_t index = 0; index < query.joins.size(); ++index) {
        const auto& join = query.joins[index];
        append(std::string(join_name(join.kind)) +
               (plan.joins[index].slots ? " hash join " : " nested-loop join ") +
               source_summary(plan, index + 1));
    }
    if (query.where)
        append("Filter");
    if (!prepared.metadata_count) {
        if (!query.group_by.empty())
            append("Hash aggregate");
        else if (!plan.aggregates.empty())
            append("Global aggregate");
        if (query.having)
            append("Having filter");
        if (!plan.windows.empty())
            append("Evaluate windows (" + std::to_string(plan.windows.size()) + ")");
        if (query.qualify)
            append("Qualify");
        append("Project " + std::to_string(query.projections.size()) + " columns");
    }
    if (query.distinct)
        append("Distinct");
    if (!query.order_by.empty())
        append(query.limit ? "Bounded top rows" : "Order rows");
    if (query.offset)
        append("Offset " + std::to_string(query.offset));
    if (query.limit)
        append("Limit " + std::to_string(*query.limit));
}

struct RangeFilter {
    std::size_t column;
    Operation op;
    DataType type;
    Value literal;

    [[nodiscard]] bool may_match(const Segment& block) const {
        const auto& stats = block.ranges[column];
        if (!stats)
            return true;
        const auto low = compare(decode_bound(type, stats->min), literal);
        const auto high = compare(decode_bound(type, stats->max), literal);
        switch (op) {
        case equal:
            return low <= 0 && high >= 0;
        case not_equal:
            return low != 0 || high != 0;
        case less:
            return low < 0;
        case less_equal:
            return low <= 0;
        case greater:
            return high > 0;
        case greater_equal:
            return high >= 0;
        default:
            return true;
        }
    }
};

bool range_filters(const Expr& expr, const Plan& plan, std::vector<RangeFilter>& result) {
    if (expr.operation == and_)
        return range_filters(expr.args[0], plan, result) &&
               range_filters(expr.args[1], plan, result);
    auto op = expr.operation;
    if (op != equal && op != not_equal && op != less && op != less_equal && op != greater &&
        op != greater_equal)
        return false;
    const auto* field = &expr.args[0];
    const auto* literal = &expr.args[1];
    if (literal->kind == ExprKind::column_slot) {
        std::swap(field, literal);
        switch (op) {
        case less:
            op = greater;
            break;
        case less_equal:
            op = greater_equal;
            break;
        case greater:
            op = less;
            break;
        case greater_equal:
            op = less_equal;
            break;
        default:
            break;
        }
    }
    const auto numeric = [](std::optional<DataType> type) {
        return type == DataType::int64 || type == DataType::double_precision;
    };
    if (field->kind != ExprKind::column_slot || !numeric(field->type) ||
        literal->kind != ExprKind::literal || !numeric(value_type(literal->literal)))
        return false;
    result.push_back({plan.fields[field->slot].index, op, *field->type, literal->literal});
    return true;
}

std::vector<RangeFilter> scan_filters(const Select& query, const Plan& plan) {
    std::vector<RangeFilter> filters;
    if (query.where && query.joins.empty() && !range_filters(*query.where, plan, filters))
        filters.clear(); // Expressions with potential evaluation errors retain normal traversal.
    return filters;
}

bool skip_block(const Segment& block, const std::vector<RangeFilter>& filters) {
    return std::ranges::any_of(filters,
                               [&](const auto& filter) { return !filter.may_match(block); });
}

class Scanner {
  public:
    Scanner(Plan& plan, const Select& query, QueryContext& context)
        : plan_(plan), query_(query), context_(context),
          positions_(plan.sources.size(), missing_row), indexes_(plan.joins.size()),
          index_memory_(context.resources) {}

    template <typename Consumer> void run(Consumer&& consume) {
        build_indexes();
        const Row row{plan_.fields, positions_, {}, {}};
        if (plan_.sources.empty()) {
            visit(0, row, consume);
            return;
        }
        const auto visit_range = [&](std::size_t first, std::size_t end, const auto& eligible) {
            for (auto index = first; index < end; ++index) {
                context_.visit_rows(1);
                positions_[0] = index;
                if (eligible(index) && !visit(1, row, consume))
                    return false;
            }
            return true;
        };
        const auto all_rows = [](std::size_t) { return true; };
        const auto& relation = *plan_.sources[0];
        const auto* segmented = relation.scan ? relation.scan->segmented() : nullptr;
        const auto scan_segments = [&](std::size_t first, const auto& eligible) {
            const auto filters = scan_filters(query_, plan_);
            const auto& blocks = segmented->manifest().blocks;
            auto block = std::ranges::upper_bound(blocks, first, {}, &Segment::end);
            for (; block != blocks.end(); ++block) {
                if (skip_block(*block, filters))
                    ++context_.metrics.blocks_skipped;
                else if (!visit_range(first, block->end, eligible))
                    return false;
                first = block->end;
            }
            return true;
        };
        if (plan_.indexed) {
            auto& search = *plan_.indexed;
            context_.metrics.vector_lists_probed += search.probes;
            if (search.exact_scan()) {
                // A concurrent refresh may cover a newer manifest than this reader opened.
                context_.metrics.vector_candidates += relation.row_count();
            } else {
                const auto before = search.index->bytes_read();
                const auto room =
                    context_.max_scan_rows.value_or(std::numeric_limits<std::size_t>::max()) -
                    context_.metrics.rows_scanned;
                {
                    const auto candidates = search.index->candidates(
                        search.needle, search.probes, context_.resources.available(), room);
                    MemoryCharge charge(context_.resources);
                    charge.add(candidates.size() * sizeof(std::size_t));
                    context_.metrics.vector_index_bytes += search.index->bytes_read() - before;
                    context_.metrics.vector_candidates += candidates.size();
                    for (const auto candidate : candidates)
                        if (!visit_range(candidate, candidate + 1, all_rows))
                            return;
                }
                if (search.covered_rows < relation.row_count()) {
                    const auto scanned = context_.metrics.rows_scanned;
                    const auto cosine = search.index->metric() == VectorMetric::cosine;
                    const auto& field = plan_.fields[search.column_slot];
                    scan_segments(search.covered_rows, [&](std::size_t position) {
                        const auto value = field.read(position);
                        const auto* vector = std::get_if<DenseVector>(&value);
                        return vector && (!cosine || std::ranges::any_of(
                                                        vector->elements(),
                                                        [](double item) { return item != 0; }));
                    });
                    context_.metrics.vector_tail_rows_scanned += context_.metrics.rows_scanned - scanned;
                }
                return;
            }
        }
        if (!segmented) {
            if (!visit_range(0, relation.row_count(), all_rows))
                return;
        } else if (!scan_segments(0, all_rows))
            return;
        // Earlier right-side leftovers can still match the next join in the chain.
        for (std::size_t source = 1; source < plan_.sources.size(); ++source) {
            const auto& matched = indexes_[source - 1].matched;
            if (matched.empty())
                continue;
            std::fill_n(positions_.begin(), source, missing_row);
            for (std::size_t index = 0; index < matched.size(); ++index) {
                if (matched[index])
                    continue;
                context_.visit_rows(1);
                positions_[source] = index;
                if (!visit(source + 1, row, consume))
                    return;
            }
        }
    }

  private:
    struct RuntimeIndex {
        JoinIndex keys;
        std::unique_ptr<DiskJoin> disk;
        std::vector<bool> matched;
    };

    void build_indexes() {
        for (std::size_t source = 0; source < plan_.joins.size(); ++source) {
            const auto& join = plan_.joins[source];
            const auto rows = plan_.sources[source + 1]->row_count();
            auto& index = indexes_[source];
            if (preserves_right(query_.joins[source].kind)) {
                index_memory_.add(rows / 8 + (rows % 8 != 0));
                index.matched.resize(rows, false);
            }
            if (!join.slots)
                continue;
            const auto& field = plan_.fields[join.slots->second];
            context_.visit_rows(rows);
            // Leave memory for projection and aggregation even when the join could fill the budget.
            if (context_.resources.bounded() && rows != 0 &&
                (field.type == DataType::string ||
                 rows > context_.resources.available() / 4 / 128)) {
                index.disk = std::make_unique<DiskJoin>(context_.resources, rows);
                // Prepending from the tail preserves the right side's encounter order.
                for (auto row = rows; row != 0; --row) {
                    const auto key = field.read(row - 1);
                    if (!stratum::is_null(key))
                        index.disk->insert(ValueHash{}(key), row - 1);
                }
                continue;
            }
            if (context_.resources.bounded())
                index_memory_.add(rows * 128);
            for (std::size_t row = 0; row < rows; ++row) {
                auto key = field.read(row);
                if (!stratum::is_null(key))
                    index.keys[std::move(key)].push_back(row);
            }
        }
    }

    template <typename Consumer> bool visit(std::size_t source, const Row& row, Consumer& consume) {
        if (source == plan_.sources.size()) {
            return query_.where && !matches(*query_.where, row) ? true : consume(row);
        }
        const auto& join = query_.joins[source - 1];
        const auto& plan = plan_.joins[source - 1];
        bool seen = false;
        auto& index = indexes_[source - 1];
        const auto next = [&](std::size_t item) {
            seen = true;
            if (!index.matched.empty())
                index.matched[item] = true;
            positions_[source] = item;
            return visit(source + 1, row, consume);
        };
        if (plan.slots) {
            const auto key = row.read(plan.slots->first);
            if (!stratum::is_null(key)) {
                const auto matched = [&](std::size_t item) {
                    context_.visit_rows(1);
                    return next(item);
                };
                if (index.disk) {
                    const auto& field = plan_.fields[plan.slots->second];
                    if (!index.disk->probe(ValueHash{}(key), [&](std::size_t item) {
                            return !ValueEqual{}(key, field.read(item)) || matched(item);
                        }))
                        return false;
                } else if (const auto found = index.keys.find(key); found != index.keys.end()) {
                    for (const auto item : found->second) {
                        if (!matched(item))
                            return false;
                    }
                }
            }
        } else {
            for (std::size_t item = 0; item < plan_.sources[source]->row_count(); ++item) {
                context_.visit_rows(1);
                positions_[source] = item;
                if (matches(join.on, row) && !next(item))
                    return false;
            }
        }
        if (!seen && (join.kind == JoinKind::left || join.kind == JoinKind::full)) {
            positions_[source] = missing_row;
            return visit(source + 1, row, consume);
        }
        return true;
    }

    Plan& plan_;
    const Select& query_;
    QueryContext& context_;
    std::vector<std::size_t> positions_;
    std::vector<RuntimeIndex> indexes_;
    MemoryCharge index_memory_;
};

struct AggregateState {
    Value value;
    std::int64_t seen = 0;
    long double real_total = 0;
    std::int64_t integer_total = 0;
    bool real = false;
    std::size_t retained_value = 0;
    std::unique_ptr<std::unordered_set<Value, ValueHash, ValueEqual>> distinct_values;

    void consume(const Aggregate& aggregate, const Row& row, MemoryCharge& memory) {
        if (aggregate.filter && !matches(*aggregate.filter, row))
            return;
        if (!aggregate.input) {
            seen = checked_add(seen, 1);
            return;
        }
        auto item = evaluate(*aggregate.input, row);
        if (stratum::is_null(item))
            return;
        if (aggregate.distinct) {
            if (!distinct_values) {
                distinct_values =
                    std::make_unique<std::unordered_set<Value, ValueHash, ValueEqual>>();
            }
            if (distinct_values->contains(item))
                return;
            memory.add(row_memory(std::span(&item, 1)) + 48);
            distinct_values->insert(item);
        }
        seen = checked_add(seen, 1);
        switch (aggregate.operation) {
        case count:
            return;
        case min:
        case max:
            if (seen == 1 || (aggregate.operation == min ? compare(item, value) < 0
                                                         : compare(item, value) > 0)) {
                const auto bytes = row_memory(std::span(&item, 1));
                if (bytes > retained_value) {
                    memory.add(bytes - retained_value);
                    retained_value = bytes;
                }
                value = std::move(item);
            }
            return;
        case sum:
        case avg:
            if (const auto* number = std::get_if<std::int64_t>(&item)) {
                if (real || aggregate.operation == avg)
                    real_total += static_cast<long double>(*number);
                else
                    integer_total = checked_add(integer_total, *number);
            } else if (const auto* floating = std::get_if<double>(&item)) {
                if (!real) {
                    real_total += static_cast<long double>(integer_total);
                    real = true;
                }
                real_total += static_cast<long double>(*floating);
            } else {
                invalid("aggregate requires numeric values");
            }
            return;
        default:
            invalid("invalid aggregate");
        }
    }

    [[nodiscard]] Value finish(Operation op) const {
        if (op == count)
            return seen;
        if (seen == 0)
            return {};
        if (op == min || op == max)
            return value;
        if (op == sum && !real)
            return integer_total;
        const auto real_result = static_cast<double>(
            op == avg ? real_total / static_cast<long double>(seen) : real_total);
        if (!std::isfinite(real_result)) {
            throw Error(ErrorCode::arithmetic, "floating-point aggregate is out of range");
        }
        return real_result;
    }
};

struct Group {
    const Key* key;
    std::vector<AggregateState> states;
};

class Results {
  public:
    Results(const Select& query, const QueryOptions& options, QueryResult& result,
            QueryResources& resources, const std::vector<bool>& qualify_aliases)
        : query_(query), result_(result), resources_(resources), qualify_aliases_(qualify_aliases),
          distinct_memory_(resources), order_memory_(resources),
          sorter_(resources,
                  [this](const Candidate& a, const Candidate& b) { return precedes(a, b); }),
          limit_(query.limit.value_or(unlimited)),
          needs_probe_(options.max_rows && *options.max_rows < limit_),
          cap_(needs_probe_ ? *options.max_rows : limit_),
          ordered_cap_(cap_ + static_cast<std::size_t>(needs_probe_) > unlimited - query.offset
                           ? unlimited
                           : cap_ + static_cast<std::size_t>(needs_probe_) + query.offset) {}

    [[nodiscard]] bool immediately_empty() const { return cap_ == 0 && !needs_probe_; }

    bool add(const Row& row) {
        auto& projection = candidate_.values;
        projection.clear();
        if (query_.qualify) {
            projection.resize(query_.projections.size());
            for (std::size_t index = 0; index < qualify_aliases_.size(); ++index)
                if (qualify_aliases_[index])
                    projection[index] = evaluate(query_.projections[index].expression, row);
            auto condition_row = row;
            condition_row.projected = projection;
            if (!matches(*query_.qualify, condition_row))
                return true;
        }
        if (query_.order_by.empty() && !query_.distinct && skipped_ < query_.offset) {
            ++skipped_;
            return true;
        }
        if (query_.qualify) {
            for (std::size_t index = 0; index < projection.size(); ++index)
                if (!qualify_aliases_[index])
                    projection[index] = evaluate(query_.projections[index].expression, row);
        } else {
            projection.reserve(query_.projections.size());
            for (const auto& field : query_.projections)
                projection.push_back(evaluate(field.expression, row));
        }
        if (query_.distinct) {
            if (seen_.contains(projection))
                return true;
            if (resources_.bounded())
                distinct_memory_.add(row_memory(projection) + 64);
            seen_.insert(projection);
        }
        if (query_.order_by.empty())
            return append_direct(std::move(projection));

        auto& keys = candidate_.sort_keys;
        keys.clear();
        keys.reserve(query_.order_by.size());
        for (const auto& order : query_.order_by) {
            keys.push_back(order.projection ? projection[*order.projection]
                                            : evaluate(order.expression, row));
        }
        candidate_.ordinal = ordinal_++;
        const auto before = [this](const Candidate& lhs, const Candidate& rhs) {
            return precedes(lhs, rhs);
        };
        if (resources_.bounded()) {
            const auto bytes = candidate_memory(candidate_);
            if (ordered_.size() == ordered_cap_) {
                if (!before(candidate_, ordered_.front()))
                    return true;
                const auto released = candidate_memory(ordered_.front());
                if (bytes <= resources_.available() + released) {
                    std::pop_heap(ordered_.begin(), ordered_.end(), before);
                    order_memory_.subtract(released);
                    std::swap(ordered_.back(), candidate_);
                    order_memory_.add(bytes);
                    std::push_heap(ordered_.begin(), ordered_.end(), before);
                    return true;
                }
                flush();
            } else if (bytes > resources_.available() / 2 && !ordered_.empty()) {
                flush();
            }
            order_memory_.add(bytes);
            ordered_.push_back(std::move(candidate_));
            if (ordered_cap_ != unlimited)
                std::push_heap(ordered_.begin(), ordered_.end(), before);
            return true;
        }
        if (ordered_cap_ == unlimited) {
            ordered_.push_back(std::move(candidate_));
        } else if (ordered_.size() < ordered_cap_) {
            ordered_.push_back(std::move(candidate_));
            std::push_heap(ordered_.begin(), ordered_.end(), before);
        } else if (precedes(candidate_, ordered_.front())) {
            std::pop_heap(ordered_.begin(), ordered_.end(), before);
            std::swap(ordered_.back(), candidate_);
            std::push_heap(ordered_.begin(), ordered_.end(), before);
        }
        return true;
    }

    void finish() {
        if (resources_.bounded() && !query_.order_by.empty()) {
            if (spilled_) {
                flush();
                sorter_.drain(
                    [&](Candidate&& item) { return append_direct(std::move(item.values)); });
            } else {
                const auto before = [this](const Candidate& a, const Candidate& b) {
                    return precedes(a, b);
                };
                std::sort(ordered_.begin(), ordered_.end(), before);
                // Convert retained sort charges to result charges as rows are consumed.
                order_memory_.clear();
                for (auto& item : ordered_) {
                    if (!append_direct(std::move(item.values)))
                        break;
                }
            }
            return;
        }
        if (ordered_.empty())
            return;
        const auto before = [this](const Candidate& lhs, const Candidate& rhs) {
            return precedes(lhs, rhs);
        };
        if (ordered_cap_ == unlimited)
            std::sort(ordered_.begin(), ordered_.end(), before);
        else
            std::sort_heap(ordered_.begin(), ordered_.end(), before);
        const auto start = std::min(query_.offset, ordered_.size());
        const auto count = std::min(ordered_.size() - start, cap_);
        result_.rows.reserve(count);
        for (std::size_t index = start; index < start + count; ++index) {
            result_.rows.push_back(std::move(ordered_[index].values));
        }
        result_.truncated = needs_probe_ && ordered_.size() - start > cap_;
    }

  private:
    void flush() {
        order_memory_.clear();
        sorter_.flush(ordered_);
        spilled_ = true;
    }

    bool append_direct(std::vector<Value> projection) {
        if (skipped_ < query_.offset) {
            ++skipped_;
            return true;
        }
        if (result_.rows.size() == cap_) {
            result_.truncated = true;
            return false;
        }
        if (resources_.bounded())
            resources_.retain(row_memory(projection) + 2 * sizeof(std::vector<Value>));
        result_.rows.push_back(std::move(projection));
        return needs_probe_ || result_.rows.size() < cap_;
    }

    bool precedes(const Candidate& lhs, const Candidate& rhs) const {
        for (std::size_t index = 0; index < query_.order_by.size(); ++index) {
            const auto& order = query_.order_by[index];
            const auto& a = lhs.sort_keys[index];
            const auto& b = rhs.sort_keys[index];
            const auto outcome = compare_order(a, b, order.descending, order.nulls_first);
            if (outcome != 0)
                return outcome < 0;
        }
        return lhs.ordinal < rhs.ordinal;
    }

    static constexpr auto unlimited = std::numeric_limits<std::size_t>::max();
    const Select& query_;
    QueryResult& result_;
    QueryResources& resources_;
    const std::vector<bool>& qualify_aliases_;
    MemoryCharge distinct_memory_;
    MemoryCharge order_memory_;
    ExternalSort sorter_;
    bool spilled_ = false;
    std::size_t limit_;
    bool needs_probe_;
    std::size_t cap_;
    std::size_t ordered_cap_;
    std::size_t skipped_ = 0;
    std::size_t ordinal_ = 0;
    std::unordered_set<Key, KeyHash, KeyEqual> seen_;
    std::vector<Candidate> ordered_;
    Candidate candidate_;
};

template <typename Produce>
void window_rows(const Plan& plan, bool grouped, std::size_t group_width, Results& results,
                 QueryResources& resources, Produce&& produce) {
    struct WindowRow {
        std::variant<std::vector<std::size_t>, Key> input;
        Key values;
    };
    std::vector<WindowRow> rows;
    MemoryCharge inputs(resources);
    produce([&](const Row& row) {
        inputs.add(2 * sizeof(WindowRow) + plan.windows.size() * sizeof(Value));
        if (grouped) {
            inputs.add(row_memory(row.grouping) + row_memory(row.aggregates));
            Key values;
            values.reserve(row.grouping.size() + row.aggregates.size());
            values.insert(values.end(), row.grouping.begin(), row.grouping.end());
            values.insert(values.end(), row.aggregates.begin(), row.aggregates.end());
            rows.push_back({std::move(values), Key(plan.windows.size())});
        } else {
            inputs.add(row.positions.size_bytes());
            rows.push_back({std::vector<std::size_t>(row.positions.begin(), row.positions.end()),
                            Key(plan.windows.size())});
        }
        return true;
    });

    const auto row_view = [&](const WindowRow& buffered) -> Row {
        if (const auto* positions = std::get_if<std::vector<std::size_t>>(&buffered.input))
            return {plan.fields, *positions, {}, {}, buffered.values};
        const auto values = std::span(std::get<Key>(buffered.input));
        return {plan.fields, {}, values.first(group_width), values.subspan(group_width),
                buffered.values};
    };

    for (std::size_t slot = 0; slot < plan.windows.size(); ++slot) {
        const auto& window = plan.windows[slot];
        const auto keys = std::span(window.keys);
        MemoryCharge key_memory(resources);
        std::unordered_map<Key, std::vector<WindowEntry>, KeyHash, KeyEqual> partitions;
        for (std::size_t index = 0; index < rows.size(); ++index) {
            const auto input = row_view(rows[index]);
            Key partition;
            partition.reserve(window.partition_keys);
            for (const auto& key : keys.first(window.partition_keys))
                partition.push_back(evaluate(key, input));
            if (resources.bounded() && !partitions.contains(partition))
                key_memory.add(row_memory(partition) + 96);
            Key order;
            order.reserve(window.ordering.size());
            for (const auto& key : keys.subspan(window.partition_keys))
                order.push_back(evaluate(key, input));
            const auto eligible = !window.filter || matches(*window.filter, input);
            auto value = window.input && eligible ? evaluate(*window.input, input) : Value{};
            if (resources.bounded()) {
                key_memory.add(row_memory(order) + 2 * sizeof(WindowEntry));
                key_memory.add(row_memory(std::span(&value, 1)) - sizeof(Value));
            }
            partitions[std::move(partition)].push_back(
                {index, std::move(order), std::move(value), eligible});
        }
        for (auto& entry : partitions) {
            evaluate_partition(window, entry.second, resources, [&](std::size_t index, Value value) {
                if (resources.bounded())
                    inputs.add(row_memory(std::span(&value, 1)) - sizeof(Value));
                rows[index].values[slot] = std::move(value);
            });
        }
    }

    for (const auto& row : rows) {
        if (!results.add(row_view(row)))
            break;
    }
}

template <typename Consumer>
void aggregate_rows(const Select& query, Plan& plan, Scanner& scanner, QueryResources& resources,
                    Consumer&& consume) {
    MemoryCharge memory(resources);
    std::unordered_map<Key, std::size_t, KeyHash, KeyEqual> index;
    std::vector<Group> groups;
    Key key;
    key.reserve(query.group_by.size());
    if (query.group_by.empty()) {
        memory.add(sizeof(Group) + plan.aggregates.size() * sizeof(AggregateState));
        groups.push_back({&key, std::vector<AggregateState>(plan.aggregates.size())});
    }
    scanner.run([&](const Row& row) {
        std::size_t group = 0;
        if (!query.group_by.empty()) {
            key.clear();
            for (const auto& expression : query.group_by)
                key.push_back(evaluate(expression, row));
            const auto [entry, inserted] = index.try_emplace(key, groups.size());
            if (inserted) {
                if (resources.bounded())
                    memory.add(sizeof(Group) * 2 + 64 + row_memory(key) +
                               plan.aggregates.size() * sizeof(AggregateState));
                groups.push_back(
                    {&entry->first, std::vector<AggregateState>(plan.aggregates.size())});
            }
            group = entry->second;
        }
        for (std::size_t slot = 0; slot < plan.aggregates.size(); ++slot) {
            groups[group].states[slot].consume(plan.aggregates[slot], row, memory);
        }
        return true;
    });

    std::vector<Value> values;
    values.reserve(plan.aggregates.size());
    for (const auto& group : groups) {
        values.clear();
        for (std::size_t slot = 0; slot < group.states.size(); ++slot) {
            values.push_back(group.states[slot].finish(plan.aggregates[slot].operation));
        }
        const Row row{{}, {}, *group.key, values};
        if ((!query.having || matches(*query.having, row)) && !consume(row))
            break;
    }
}

bool metadata_count_query(const Select& query) {
    if (!query.from || query.where || !query.joins.empty() || !query.group_by.empty() ||
        query.having || query.qualify || query.distinct || !query.order_by.empty() ||
        query.projections.size() != 1) {
        return false;
    }
    const auto& expr = query.projections.front().expression;
    return expr.kind == ExprKind::call && expr.text == "count" && !expr.distinct &&
           expr.args.size() == 1 && expr.args[0].kind == ExprKind::star &&
           expr.args[0].qualifier.empty();
}

void load_fields(Plan& plan, QueryContext& context) {
    for (auto& relation : plan.sources) {
        if (relation->definition && !relation->materialized) {
            relation->materialized.emplace(run_select(*relation->definition, context, {}));
        }
    }
    for (std::size_t index = 0; index < plan.fields.size(); ++index) {
        if (!plan.required[index])
            continue;
        auto& field = plan.fields[index];
        const auto& relation = *plan.sources[field.source];
        if (relation.scan && relation.scan->segmented())
            field.scan = relation.scan.get();
        else if (relation.scan)
            field.column = &relation.scan->column(field.index);
        else
            field.materialized = &relation.materialized->rows;
    }
}

std::optional<std::int64_t> parallel_count(const PreparedSelect& prepared, QueryContext& context) {
    const auto& query = prepared.query;
    const auto& plan = prepared.plan;
    if (context.options.threads <= 1 || plan.reads_outer_row || !plan.expression_queries.empty() ||
        plan.sources.size() != 1 || !query.where || query.having ||
        query.qualify ||
        query.distinct || !query.group_by.empty() || !query.order_by.empty() || query.offset != 0 ||
        query.projections.size() != 1 || plan.aggregates.size() != 1 ||
        plan.aggregates.front().operation != count || plan.aggregates.front().input ||
        plan.aggregates.front().filter ||
        query.projections.front().expression.kind != ExprKind::aggregate_slot ||
        !plan.sources.front()->scan)
        return std::nullopt;
    const auto* table = plan.sources.front()->scan->segmented();
    if (!table)
        return std::nullopt;
    const auto& blocks = table->manifest().blocks;
    auto workers = std::min(context.options.threads, blocks.size());
    const auto filters = scan_filters(query, plan);
    std::vector<std::size_t> active;
    for (std::size_t index = 0; index < blocks.size(); ++index) {
        if (skip_block(blocks[index], filters))
            continue;
        active.push_back(index);
    }
    workers = std::min(workers, active.size());
    if (workers < 2)
        return std::nullopt;
    for (const auto index : active)
        context.visit_rows(blocks[index].end - (index == 0 ? 0 : blocks[index - 1].end));
    context.metrics.blocks_skipped += blocks.size() - active.size();
    context.metrics.scan_workers = std::max(context.metrics.scan_workers, workers);
    auto worker_memory =
        context.scan_memory.value_or(std::numeric_limits<std::size_t>::max()) / workers;
    if (!context.scan_memory)
        worker_memory = std::numeric_limits<std::size_t>::max();

    using Partition = std::pair<std::int64_t, std::uint64_t>;
    std::vector<std::future<Partition>> tasks;
    tasks.reserve(workers);
    for (std::size_t worker = 0; worker < workers; ++worker) {
        tasks.push_back(std::async(std::launch::async, [&, worker] {
            auto fields = plan.fields;
            std::int64_t matches_count = 0;
            std::uint64_t bytes = 0;
            const auto first = active.size() * worker / workers;
            const auto end = active.size() * (worker + 1) / workers;
            for (auto offset = first; offset < end; ++offset) {
                const auto block = table->open(active[offset]);
                std::uint64_t charged = 0;
                for (std::size_t slot = 0; slot < fields.size(); ++slot) {
                    if (!plan.required[slot])
                        continue;
                    const auto column = fields[slot].index;
                    const auto size = block->column_memory(column);
                    if (size > worker_memory - charged)
                        throw Error(ErrorCode::resource_limit,
                                    "parallel scan exceeded its memory budget");
                    charged += size;
                    fields[slot].column = &block->column(column);
                }
                std::array<std::size_t, 1> positions{};
                const Row row{fields, positions, {}, {}};
                for (; positions[0] < block->summary().rows; ++positions[0]) {
                    if (matches(*query.where, row))
                        matches_count = checked_add(matches_count, 1);
                }
                bytes += block->bytes_read();
            }
            return Partition{matches_count, bytes};
        }));
    }
    std::int64_t total = 0;
    for (auto& task : tasks) {
        const auto [matches_count, bytes] = task.get();
        total = checked_add(total, matches_count);
        context.metrics.storage_bytes_read += bytes;
    }
    return total;
}

void coerce_set_rows(std::vector<Key>& rows, const std::vector<ResultColumn>& columns) {
    for (auto& row : rows) {
        for (std::size_t index = 0; index < row.size(); ++index) {
            const auto type = columns[index].type;
            auto& cell = row[index];
            if (!type || stratum::is_null(cell) || value_type(cell) == type)
                continue;
            if (type == DataType::double_precision) {
                if (const auto* integer = std::get_if<std::int64_t>(&cell)) {
                    cell = static_cast<double>(*integer);
                    continue;
                }
            }
            invalid("set operation received a value of an incompatible type. Use CAST");
        }
    }
}

QueryResult run_combination(PreparedSelect& prepared, QueryContext& context) {
    auto left = run_select(*prepared.left, context, {}).rows;
    auto right = run_select(*prepared.right, context, {}).rows;
    coerce_set_rows(left, prepared.columns);
    coerce_set_rows(right, prepared.columns);
    const auto& operation = *prepared.query.combination;
    QueryResult result;
    result.columns = prepared.columns;
    if (operation.kind == SetKind::unite && operation.all) {
        left.insert(left.end(), std::make_move_iterator(right.begin()),
                    std::make_move_iterator(right.end()));
        result.rows = std::move(left);
        return result;
    }
    MemoryCharge keys(context.resources);
    std::unordered_set<Key, KeyHash, KeyEqual> emitted;
    const auto emit = [&](Key& row) {
        if (!operation.all) {
            if (emitted.contains(row))
                return;
            if (context.resources.bounded())
                keys.add(row_memory(row) + 64);
            emitted.insert(row);
        }
        result.rows.push_back(std::move(row));
    };
    if (operation.kind == SetKind::unite) {
        for (auto& row : left)
            emit(row);
        for (auto& row : right)
            emit(row);
        return result;
    }

    std::unordered_map<Key, std::size_t, KeyHash, KeyEqual> right_counts;
    for (auto& row : right) {
        const auto [entry, inserted] = right_counts.try_emplace(std::move(row), 0);
        if (inserted && context.resources.bounded())
            keys.add(sizeof(std::size_t) + 64); // Operand rows already count against the budget.
        ++entry->second;
    }
    for (auto& row : left) {
        const auto found = right_counts.find(row);
        const auto present = found != right_counts.end() && found->second != 0;
        if (present && operation.all)
            --found->second;
        if (present == (operation.kind == SetKind::intersect))
            emit(row);
    }
    return result;
}

QueryResult run_select(PreparedSelect& prepared, QueryContext& context,
                       const QueryOptions& options) {
    if (prepared.query.combination)
        return run_combination(prepared, context);
    auto& query = prepared.query;
    auto& plan = prepared.plan;
    QueryResult result;
    result.columns = prepared.columns;
    if (prepared.metadata_count) {
        if (query.offset != 0 || query.limit == 0)
            return result;
        if (options.max_rows == 0) {
            result.truncated = true;
            return result;
        }
        const auto rows = plan.sources.front()->row_count();
        if (rows > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            throw Error(ErrorCode::arithmetic, "COUNT result exceeds INT64 range");
        }
        result.rows.push_back({static_cast<std::int64_t>(rows)});
        return result;
    }

    Results results(query, options, result, context.resources, plan.qualify_aliases);
    if (results.immediately_empty())
        return result;
    if (const auto counted = parallel_count(prepared, context)) {
        if (options.max_rows == 0)
            result.truncated = true;
        else
            result.rows.push_back({*counted});
        return result;
    }
    load_fields(plan, context);
    Scanner scanner(plan, query, context);
    const auto grouped = !plan.aggregates.empty() || !query.group_by.empty();
    const auto produce = [&](const auto& consume) {
        if (grouped)
            aggregate_rows(query, plan, scanner, context.resources, consume);
        else
            scanner.run(consume);
    };
    if (!plan.windows.empty()) {
        window_rows(plan, grouped, query.group_by.size(), results, context.resources, produce);
    } else {
        produce([&](const Row& row) { return results.add(row); });
    }
    results.finish();
    return result;
}

} // namespace

void add_fields(std::vector<Field>& fields, const Table& table, std::string_view qualifier,
                std::size_t source) {
    const auto columns = table.schema().columns();
    for (std::size_t index = 0; index < columns.size(); ++index) {
        fields.push_back({columns[index].name, std::string(qualifier), source, index,
                          columns[index].type, &table.column(index)});
    }
}

QueryResult execute_select(Select query, const Catalog& catalog, const QueryOptions& options) {
    QueryContext context(catalog, options);
    auto prepared = prepare(std::move(query), {}, context);
    if (options.max_memory_bytes && !context.physical_tables.empty()) {
        context.scan_memory = *options.max_memory_bytes / 2 / context.physical_tables.size();
        for (auto& entry : context.physical_tables)
            entry.second->scan->limit(context.scan_memory);
    }
    QueryResult result;
    if (prepared.query.explain) {
        result.columns.push_back({"plan", DataType::string});
        std::unordered_set<const Relation*> described;
        describe_plan(prepared, result.rows, described, "");
        if (options.max_rows && result.rows.size() > *options.max_rows) {
            result.rows.resize(*options.max_rows);
            result.truncated = true;
        }
    } else {
        result = run_select(prepared, context, options);
    }
    for (const auto& [name, relation] : context.physical_tables) {
        const auto bytes = relation->scan->bytes_read();
        auto& total = context.metrics.storage_bytes_read;
        total += std::min(bytes, std::numeric_limits<std::uint64_t>::max() - total);
    }
    result.metrics = context.metrics;
    return result;
}

} // namespace stratum::detail
