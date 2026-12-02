#include "sql/select.hpp"

#include "sql/spill.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <future>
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

struct Plan {
    std::vector<RelationPtr> sources;
    std::vector<Field> fields;
    std::vector<JoinPlan> joins;
    std::vector<Aggregate> aggregates;
    std::vector<bool> required;
};

struct PreparedSelect {
    Select query;
    Plan plan;
    std::vector<ResultColumn> columns;
    bool metadata_count = false;
    std::size_t depth = 1;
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
PreparedSelect prepare(Select query, const Scope& inherited, QueryContext& context);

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
        expr.kind == ExprKind::call)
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
            bind_expression(projection.expression, plan.fields, &plan.aggregates);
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
            bind_expression(order.expression, plan.fields, &plan.aggregates);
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

Plan bind_select(Select& query, const Scope& scope, QueryContext& context) {
    Plan plan;
    if (query.from)
        add_source(plan, *query.from, scope, context);
    for (auto& join : query.joins) {
        const auto right = plan.sources.size();
        add_source(plan, join.source, scope, context);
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
        bind_expression(*query.where, plan.fields);
        require_boolean(*query.where);
    }
    for (auto& expression : query.group_by)
        bind_expression(expression, plan.fields);
    bind_projections(query, plan);
    if (query.having) {
        bind_expression(*query.having, plan.fields, &plan.aggregates);
        require_boolean(*query.having);
    }
    bind_order(query, plan);
    if (!plan.aggregates.empty() || !query.group_by.empty()) {
        for (auto& projection : query.projections) {
            bind_grouped(projection.expression, query.group_by);
        }
        if (query.having)
            bind_grouped(*query.having, query.group_by);
        for (auto& order : query.order_by) {
            if (!order.projection)
                bind_grouped(order.expression, query.group_by);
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
    const auto mark = [&](const Expr& expression) { mark_fields(expression, plan.required); };
    if (query.where)
        mark(*query.where);
    if (query.having)
        mark(*query.having);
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
    }
}

PreparedSelect prepare(Select query, const Scope& inherited, QueryContext& context) {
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

    // Bind against headers first. A physical column is decoded only when execution needs it.
    const auto count_candidate = metadata_count_query(query);
    auto plan = bind_select(query, scope, context);
    mark_fields(query, plan);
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
    if (depth > 48)
        invalid("query depends on too many nested relations");
    return {std::move(query), std::move(plan), std::move(columns), metadata_count, depth};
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

void describe_plan(const PreparedSelect& prepared, std::vector<std::vector<Value>>& rows,
                   std::unordered_set<const Relation*>& described, const std::string& indent) {
    const auto& query = prepared.query;
    const auto& plan = prepared.plan;
    const auto append = [&](const std::string& step) { rows.push_back({indent + step}); };
    for (const auto& source : plan.sources) {
        if (source->definition && described.insert(source.get()).second) {
            append("Materialize " + source->name);
            describe_plan(*source->definition, rows, described, indent + "  ");
        }
    }
    if (prepared.metadata_count) {
        append("Count rows from table metadata");
    } else if (query.from) {
        append("Column scan " + source_summary(plan, 0));
    } else {
        append("Single constant row");
    }
    for (std::size_t index = 0; index < query.joins.size(); ++index) {
        const auto& join = query.joins[index];
        append(std::string(join.left ? "Left " : "Inner ") +
               (plan.joins[index].slots ? "hash join " : "nested-loop join ") +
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
        const auto visit_range = [&](std::size_t first, std::size_t end) {
            for (auto index = first; index < end; ++index) {
                context_.visit_rows(1);
                positions_[0] = index;
                if (!visit(1, row, consume))
                    return false;
            }
            return true;
        };
        const auto& relation = *plan_.sources[0];
        const auto* segmented = relation.scan ? relation.scan->segmented() : nullptr;
        if (!segmented) {
            (void)visit_range(0, relation.row_count());
            return;
        }
        const auto filters = scan_filters(query_, plan_);
        std::size_t first = 0;
        for (const auto& block : segmented->manifest().blocks) {
            if (skip_block(block, filters))
                ++context_.metrics.blocks_skipped;
            else if (!visit_range(first, block.end))
                break;
            first = block.end;
        }
    }

  private:
    struct RuntimeIndex {
        JoinIndex keys;
        std::unique_ptr<DiskJoin> disk;
    };

    void build_indexes() {
        for (std::size_t source = 0; source < plan_.joins.size(); ++source) {
            const auto& join = plan_.joins[source];
            if (!join.slots)
                continue;
            const auto& field = plan_.fields[join.slots->second];
            const auto rows = plan_.sources[field.source]->row_count();
            context_.visit_rows(rows);
            auto& index = indexes_[source];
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
        if (plan.slots) {
            const auto key = row.read(plan.slots->first);
            if (!stratum::is_null(key)) {
                auto& index = indexes_[source - 1];
                const auto next = [&](std::size_t item) {
                    seen = true;
                    context_.visit_rows(1);
                    positions_[source] = item;
                    return visit(source + 1, row, consume);
                };
                if (index.disk) {
                    const auto& field = plan_.fields[plan.slots->second];
                    if (!index.disk->probe(ValueHash{}(key), [&](std::size_t item) {
                            return !ValueEqual{}(key, field.read(item)) || next(item);
                        }))
                        return false;
                } else if (const auto found = index.keys.find(key); found != index.keys.end()) {
                    for (const auto item : found->second) {
                        if (!next(item))
                            return false;
                    }
                }
            }
        } else {
            for (std::size_t index = 0; index < plan_.sources[source]->row_count(); ++index) {
                context_.visit_rows(1);
                positions_[source] = index;
                if (matches(join.on, row)) {
                    seen = true;
                    if (!visit(source + 1, row, consume))
                        return false;
                }
            }
        }
        if (join.left && !seen) {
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
            QueryResources& resources)
        : query_(query), result_(result), resources_(resources), distinct_memory_(resources),
          order_memory_(resources),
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
        if (query_.order_by.empty() && !query_.distinct && skipped_ < query_.offset) {
            ++skipped_;
            return true;
        }
        auto& projection = candidate_.values;
        projection.clear();
        projection.reserve(query_.projections.size());
        for (const auto& field : query_.projections) {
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
            const bool a_null = stratum::is_null(a);
            const bool b_null = stratum::is_null(b);
            if (a_null || b_null) {
                if (a_null != b_null)
                    return order.nulls_first ? a_null : !a_null;
                continue;
            }
            const auto cmp = compare(a, b);
            if (cmp != 0)
                return order.descending ? cmp > 0 : cmp < 0;
        }
        return lhs.ordinal < rhs.ordinal;
    }

    static constexpr auto unlimited = std::numeric_limits<std::size_t>::max();
    const Select& query_;
    QueryResult& result_;
    QueryResources& resources_;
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

void aggregate_rows(const Select& query, Plan& plan, Scanner& scanner, Results& results,
                    QueryResources& resources) {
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
        if ((!query.having || matches(*query.having, row)) && !results.add(row))
            break;
    }
}

bool metadata_count_query(const Select& query) {
    if (!query.from || query.where || !query.joins.empty() || !query.group_by.empty() ||
        query.having || query.distinct || !query.order_by.empty() ||
        query.projections.size() != 1) {
        return false;
    }
    const auto& expr = query.projections.front().expression;
    return expr.kind == ExprKind::call && expr.text == "count" && !expr.distinct &&
           expr.args.size() == 1 && expr.args[0].kind == ExprKind::star &&
           expr.args[0].qualifier.empty();
}

QueryResult run_select(PreparedSelect& prepared, QueryContext& context,
                       const QueryOptions& options);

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
    if (context.options.threads <= 1 || plan.sources.size() != 1 || !query.where || query.having ||
        query.distinct || !query.group_by.empty() || !query.order_by.empty() || query.offset != 0 ||
        query.projections.size() != 1 || plan.aggregates.size() != 1 ||
        plan.aggregates.front().operation != count || plan.aggregates.front().input ||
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

QueryResult run_select(PreparedSelect& prepared, QueryContext& context,
                       const QueryOptions& options) {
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

    Results results(query, options, result, context.resources);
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
    if (!plan.aggregates.empty() || !query.group_by.empty()) {
        aggregate_rows(query, plan, scanner, results, context.resources);
    } else {
        scanner.run([&](const Row& row) { return results.add(row); });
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
