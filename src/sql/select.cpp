#include "sql/select.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace stratum::detail {
namespace {

using enum Operation;
using TablePtr = std::shared_ptr<const Table>;
using Key = std::vector<Value>;
using JoinIndex = std::unordered_map<Value, std::vector<std::size_t>, ValueHash, ValueEqual>;

[[noreturn]] void invalid(std::string message) {
    throw Error(ErrorCode::sql_semantic, std::move(message));
}

struct JoinPlan {
    std::optional<std::pair<std::size_t, std::size_t>> slots;
    JoinIndex index;
};

struct Plan {
    std::vector<TablePtr> tables;
    std::vector<Field> fields;
    std::vector<JoinPlan> joins;
    std::vector<Aggregate> aggregates;
};

bool is_join_key(const Expr& expr) {
    return expr.operation == equal && expr.args[0].kind == ExprKind::column_slot &&
           expr.args[1].kind == ExprKind::column_slot;
}

void add_source(Plan& plan, const Source& source, const Catalog& catalog,
                std::unordered_map<std::string_view, TablePtr>& snapshots) {
    const std::string_view alias = source.alias.empty() ? source.table : source.alias;
    for (const auto& field : plan.fields) {
        if (field.qualifier == alias) {
            invalid("duplicate source alias '" + std::string(alias) + "'");
        }
    }
    const auto [it, inserted] = snapshots.try_emplace(source.table);
    if (inserted)
        it->second = catalog.load(source.table);
    add_fields(plan.fields, *it->second, alias, plan.tables.size());
    plan.tables.push_back(it->second);
}

Expr wildcard_field(const Field& field, std::size_t offset) {
    Expr expression;
    expression.kind = ExprKind::column;
    expression.offset = offset;
    expression.text = field.name;
    expression.qualifier = field.qualifier;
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
        for (const auto& field : plan.fields) {
            if (expr.qualifier.empty() || expr.qualifier == field.qualifier) {
                expanded.push_back({wildcard_field(field, expr.offset), {}});
            }
        }
        if (expanded.size() == start)
            invalid("wildcard has no matching table");
    }
    query.projections = std::move(expanded);
    for (auto& projection : query.projections) {
        bind_expression(projection.expression, plan.fields, &plan.aggregates);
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

Plan bind_select(Select& query, const Catalog& catalog) {
    Plan plan;
    std::unordered_map<std::string_view, TablePtr> snapshots;
    if (query.from)
        add_source(plan, *query.from, catalog, snapshots);
    for (auto& join : query.joins) {
        const auto right = plan.tables.size();
        add_source(plan, join.source, catalog, snapshots);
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

QueryResult describe_plan(const Select& query, const Plan& plan) {
    QueryResult result;
    result.columns.push_back({"plan", DataType::string});
    const auto append = [&](std::string step) { result.rows.push_back({std::move(step)}); };
    if (query.from)
        append("Column scan " + query.from->table + " (" +
               std::to_string(plan.tables.front()->row_count()) + " rows)");
    else
        append("Single constant row");
    for (std::size_t index = 0; index < query.joins.size(); ++index) {
        const auto& join = query.joins[index];
        append(std::string(join.left ? "Left " : "Inner ") +
               (plan.joins[index].slots ? "hash join " : "nested-loop join ") + join.source.table);
    }
    if (query.where)
        append("Filter");
    if (!query.group_by.empty())
        append("Hash aggregate");
    else if (!plan.aggregates.empty())
        append("Global aggregate");
    if (query.having)
        append("Having filter");
    append("Project " + std::to_string(query.projections.size()) + " columns");
    if (query.distinct)
        append("Distinct");
    if (!query.order_by.empty())
        append(query.limit ? "Bounded top rows" : "Order rows");
    if (query.offset)
        append("Offset " + std::to_string(query.offset));
    if (query.limit)
        append("Limit " + std::to_string(*query.limit));
    return result;
}

class Scanner {
  public:
    Scanner(Plan& plan, const Select& query, QueryMetrics& metrics)
        : plan_(plan), query_(query), metrics_(metrics),
          positions_(plan.tables.size(), missing_row) {}

    template <typename Consumer> void run(Consumer&& consume) {
        build_indexes();
        const Row row{plan_.fields, positions_, {}, {}};
        if (plan_.tables.empty()) {
            visit(0, row, consume);
            return;
        }
        for (std::size_t index = 0; index < plan_.tables[0]->row_count(); ++index) {
            ++metrics_.rows_scanned;
            positions_[0] = index;
            if (!visit(1, row, consume))
                break;
        }
    }

  private:
    void build_indexes() {
        for (auto& join : plan_.joins) {
            if (!join.slots)
                continue;
            const auto& column = *plan_.fields[join.slots->second].column;
            for (std::size_t index = 0; index < column.size(); ++index) {
                auto key = column.value_at(index);
                if (!stratum::is_null(key)) {
                    join.index[std::move(key)].push_back(index);
                }
            }
            metrics_.rows_scanned += column.size();
        }
    }

    template <typename Consumer> bool visit(std::size_t source, const Row& row, Consumer& consume) {
        if (source == plan_.tables.size()) {
            return query_.where && !matches(*query_.where, row) ? true : consume(row);
        }
        const auto& join = query_.joins[source - 1];
        const auto& plan = plan_.joins[source - 1];
        bool seen = false;
        if (plan.slots) {
            const auto key = row.read(plan.slots->first);
            if (!stratum::is_null(key)) {
                const auto found = plan.index.find(key);
                if (found != plan.index.end()) {
                    seen = true;
                    for (const auto index : found->second) {
                        ++metrics_.rows_scanned;
                        positions_[source] = index;
                        if (!visit(source + 1, row, consume))
                            return false;
                    }
                }
            }
        } else {
            for (std::size_t index = 0; index < plan_.tables[source]->row_count(); ++index) {
                ++metrics_.rows_scanned;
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
    QueryMetrics& metrics_;
    std::vector<std::size_t> positions_;
};

struct AggregateState {
    Value value;
    std::int64_t seen = 0;
    long double real_total = 0;
    std::int64_t integer_total = 0;
    bool real = false;
    std::unique_ptr<std::unordered_set<Value, ValueHash, ValueEqual>> distinct_values;

    void consume(const Aggregate& aggregate, const Row& row) {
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
            if (!distinct_values->insert(item).second)
                return;
        }
        seen = checked_add(seen, 1);
        switch (aggregate.operation) {
        case count:
            return;
        case min:
        case max:
            if (seen == 1 || (aggregate.operation == min ? compare(item, value) < 0
                                                         : compare(item, value) > 0)) {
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

struct Candidate {
    std::vector<Value> values;
    std::vector<Value> sort_keys;
    std::size_t ordinal = 0;
};

class Results {
  public:
    Results(const Select& query, const QueryOptions& options, QueryResult& result)
        : query_(query), result_(result), limit_(query.limit.value_or(unlimited)),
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
        if (query_.distinct && !seen_.insert(projection).second)
            return true;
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
    bool append_direct(std::vector<Value> projection) {
        if (skipped_ < query_.offset) {
            ++skipped_;
            return true;
        }
        if (result_.rows.size() == cap_) {
            result_.truncated = true;
            return false;
        }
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

void aggregate_rows(const Select& query, Plan& plan, Scanner& scanner, Results& results) {
    std::unordered_map<Key, std::size_t, KeyHash, KeyEqual> index;
    std::vector<Group> groups;
    Key key;
    key.reserve(query.group_by.size());
    if (query.group_by.empty()) {
        groups.push_back({&key, std::vector<AggregateState>(plan.aggregates.size())});
    }
    scanner.run([&](const Row& row) {
        std::size_t group = 0;
        if (!query.group_by.empty()) {
            key.clear();
            for (const auto& expression : query.group_by)
                key.push_back(evaluate(expression, row));
            const auto [entry, inserted] = index.try_emplace(key, groups.size());
            if (inserted)
                groups.push_back(
                    {&entry->first, std::vector<AggregateState>(plan.aggregates.size())});
            group = entry->second;
        }
        for (std::size_t slot = 0; slot < plan.aggregates.size(); ++slot) {
            groups[group].states[slot].consume(plan.aggregates[slot], row);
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

QueryResult metadata_count(const Select& query, const Catalog& catalog,
                           const QueryOptions& options) {
    const auto rows = catalog.summarize(query.from->table).rows;
    QueryResult result;
    if (query.explain) {
        result.columns.push_back({"plan", DataType::string});
        if (options.max_rows == 0)
            result.truncated = true;
        else
            result.rows.push_back({std::string{"Count rows from table metadata"}});
        return result;
    }
    const auto& alias = query.projections.front().alias;
    result.columns.push_back({alias.empty() ? "count" : alias, DataType::int64});
    if (query.offset != 0 || query.limit == 0)
        return result;
    if (options.max_rows == 0) {
        result.truncated = true;
        return result;
    }
    if (rows > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw Error(ErrorCode::arithmetic, "COUNT result exceeds INT64 range");
    }
    result.rows.push_back({static_cast<std::int64_t>(rows)});
    return result;
}

} // namespace

void add_fields(std::vector<Field>& fields, const Table& table, std::string_view qualifier,
                std::size_t source) {
    const auto columns = table.schema().columns();
    for (std::size_t index = 0; index < columns.size(); ++index) {
        fields.push_back({columns[index].name, qualifier, source, &table.column(index)});
    }
}

QueryResult execute_select(Select query, const Catalog& catalog, const QueryOptions& options) {
    if (metadata_count_query(query))
        return metadata_count(query, catalog, options);
    auto plan = bind_select(query, catalog);
    if (query.explain) {
        auto result = describe_plan(query, plan);
        if (options.max_rows && result.rows.size() > *options.max_rows) {
            result.rows.resize(*options.max_rows);
            result.truncated = true;
        }
        return result;
    }

    QueryResult result;
    for (const auto& projection : query.projections) {
        result.columns.push_back({projection.alias, projection.expression.type});
    }
    Results results(query, options, result);
    if (results.immediately_empty())
        return result;

    Scanner scanner(plan, query, result.metrics);
    if (!plan.aggregates.empty() || !query.group_by.empty()) {
        aggregate_rows(query, plan, scanner, results);
    } else {
        scanner.run([&](const Row& row) { return results.add(row); });
    }
    results.finish();
    return result;
}

} // namespace stratum::detail
