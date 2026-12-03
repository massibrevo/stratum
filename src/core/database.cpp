#include "stratum/database.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <numeric>
#include <utility>

#include "db/catalog.hpp"
#include "io/csv.hpp"
#include "sql/select.hpp"
#include "storage/builder.hpp"

namespace stratum {
namespace {

using namespace detail;

QueryResult changed(std::size_t count, std::size_t scanned = 0) {
    QueryResult result;
    result.affected_rows = count;
    result.metrics.rows_scanned = scanned;
    return result;
}

QueryResult changed(std::size_t count, const QueryMetrics& metrics) {
    auto result = changed(count);
    result.metrics = metrics;
    return result;
}

[[noreturn]] void sql_error(std::string message) {
    throw Error(ErrorCode::sql_semantic, std::move(message));
}

std::size_t column_index(const Schema& schema, std::string_view name) {
    const auto index = schema.find(name);
    if (!index)
        sql_error("unknown column '" + std::string(name) + "'");
    return *index;
}

std::vector<std::size_t> insert_columns(const Schema& schema, const Insert& insert) {
    std::vector<std::size_t> result;
    if (insert.columns.empty()) {
        result.resize(schema.size());
        std::iota(result.begin(), result.end(), std::size_t{0});
        return result;
    }
    std::vector<bool> used(schema.size(), false);
    for (const auto& name : insert.columns) {
        const auto index = column_index(schema, name);
        if (used[index])
            sql_error("duplicate INSERT column '" + name + "'");
        used[index] = true;
        result.push_back(index);
    }
    return result;
}

void read_row(const Table& table, std::size_t index, std::vector<Value>& cells) {
    for (std::size_t col = 0; col < cells.size(); ++col) {
        cells[col] = table.column(col).value_at(index);
    }
}

Schema schema_from_result(const QueryResult& result) {
    using enum DataType;
    std::vector<ColumnDefinition> definitions;
    definitions.reserve(result.columns.size());
    for (std::size_t index = 0; index < result.columns.size(); ++index) {
        const auto& column = result.columns[index];
        auto type = column.type;
        if (!type) {
            for (const auto& row : result.rows) {
                const auto next = value_type(row[index]);
                if (!next)
                    continue;
                if (!type || type == next) {
                    type = next;
                } else if ((*type == int64 && *next == double_precision) ||
                           (*type == double_precision && *next == int64)) {
                    type = double_precision;
                } else {
                    sql_error("output '" + column.name +
                              "' has mixed types. Use CAST to choose a type");
                }
            }
        }
        definitions.push_back({column.name, type.value_or(string)});
    }
    return Schema(std::move(definitions));
}

class Statements {
  public:
    Statements(Catalog& catalog, const QueryOptions& options)
        : catalog_(catalog), options_(options) {}

    QueryResult operator()(Select query) const {
        return execute_select(std::move(query), catalog_, options_);
    }

    QueryResult operator()(Create create) const {
        const auto lock = catalog_.lock_writer();
        if (catalog_.contains(create.table)) {
            if (create.if_not_exists)
                return changed(0);
            sql_error("table '" + create.table + "' already exists");
        }
        if (create.select) {
            const auto result =
                execute_select(std::move(*create.select), catalog_, source_options());
            TableBuilder builder(schema_from_result(result), result.rows.size());
            for (const auto& row : result.rows)
                builder.append(row);
            catalog_.put(create.table, std::move(builder).finish());
            return changed(result.rows.size(), result.metrics);
        }
        TableBuilder builder(Schema(std::move(create.columns)));
        catalog_.put(create.table, std::move(builder).finish());
        return changed(0);
    }

    QueryResult operator()(const Drop& drop) const {
        const auto lock = catalog_.lock_writer();
        if (!catalog_.contains(drop.table)) {
            if (drop.if_exists)
                return changed(0);
            sql_error("unknown table '" + drop.table + "'");
        }
        catalog_.drop(drop.table);
        return changed(0);
    }

    QueryResult operator()(const CreateVectorIndex& create) const {
        VectorMetric metric;
        if (create.metric == "cosine")
            metric = VectorMetric::cosine;
        else if (create.metric == "l2")
            metric = VectorMetric::l2;
        else
            sql_error("IVF metric must be 'cosine' or 'l2'");
        const auto result = catalog_.create_index(
            create.name, create.table, create.column, metric, create.lists, create.replace,
            options_.max_memory_bytes.value_or(default_index_memory), options_.max_scan_rows);
        return changed(result.rows, result.visits);
    }

    QueryResult operator()(const DropIndex& drop) const {
        catalog_.drop_index(drop.name, drop.if_exists);
        return changed(0);
    }

    QueryResult operator()(const RefreshIndex& refresh) const {
        const auto result = catalog_.refresh_index(
            refresh.name, options_.max_memory_bytes.value_or(default_index_memory),
            options_.max_scan_rows);
        return changed(result.rows, result.visits);
    }

    QueryResult operator()(ShowIndexes) const {
        QueryResult result;
        result.columns = {{"name", DataType::string},   {"table", DataType::string},
                          {"column", DataType::string}, {"metric", DataType::string},
                          {"lists", DataType::int64},   {"status", DataType::string}};
        for (auto& name : catalog_.index_names()) {
            const auto index =
                catalog_.open_index(name, options_.max_memory_bytes.value_or(default_index_memory));
            std::string status = "stale";
            if (catalog_.contains(index->table())) {
                const auto table = catalog_.open_scan(index->table());
                if (table->segmented() &&
                    index->covered_rows(table->segmented()->manifest()) == index->rows())
                    status = index->rows() == table->row_count() ? "ready" : "append_pending";
            }
            if (!append(result,
                        {std::move(name), std::string(index->table()), std::string(index->column()),
                         std::string(index->metric() == VectorMetric::cosine ? "cosine" : "l2"),
                         static_cast<std::int64_t>(index->lists()),
                         std::move(status)}))
                break;
        }
        return result;
    }

    QueryResult operator()(Insert insert) const {
        const auto lock = catalog_.lock_writer();
        const Schema schema = catalog_.open_scan(insert.table)->schema();
        const auto columns = insert_columns(schema, insert);
        if (insert.select) {
            const auto result =
                execute_select(std::move(*insert.select), catalog_, source_options());
            if (result.columns.size() != columns.size()) {
                sql_error("SELECT width does not match the INSERT column list");
            }
            TableBuilder builder(schema, result.rows.size());
            std::vector<Value> row(schema.size());
            for (const auto& selected : result.rows) {
                for (std::size_t index = 0; index < selected.size(); ++index) {
                    row[columns[index]] = selected[index];
                }
                builder.append(row);
            }
            if (!result.rows.empty())
                catalog_.append(insert.table, std::move(builder).finish());
            return changed(result.rows.size(), result.metrics);
        }
        TableBuilder builder(schema, insert.rows.size());
        std::vector<Value> row(schema.size());
        for (auto& items : insert.rows) {
            if (items.size() != columns.size()) {
                sql_error("INSERT row has " + std::to_string(items.size()) + " values for " +
                          std::to_string(columns.size()) + " columns");
            }
            for (std::size_t index = 0; index < items.size(); ++index) {
                bind_expression(items[index], {});
                row[columns[index]] = evaluate(items[index]);
            }
            builder.append(row);
        }
        catalog_.append(insert.table, std::move(builder).finish());
        return changed(insert.rows.size());
    }

    QueryResult operator()(Update statement) const {
        const auto lock = catalog_.lock_writer();
        if (options_.max_scan_rows) {
            require_scan_budget(catalog_.open_scan(statement.table)->row_count());
        }
        const auto table = catalog_.load(statement.table);
        std::vector<Field> fields;
        add_fields(fields, *table, statement.table, 0);
        bind_where(statement.where, fields);

        std::vector<std::size_t> destinations;
        std::vector<bool> used(table->schema().size(), false);
        for (auto& assignment : statement.assignments) {
            const auto index = column_index(table->schema(), assignment.name);
            if (used[index])
                sql_error("duplicate UPDATE column '" + assignment.name + "'");
            used[index] = true;
            destinations.push_back(index);
            bind_expression(assignment.value, fields);
        }

        TableBuilder builder(table->schema(), table->row_count());
        std::vector<Value> cells(table->schema().size());
        std::array<std::size_t, 1> position{};
        const Row row{fields, position, {}, {}};
        std::size_t affected = 0;
        for (; position[0] < table->row_count(); ++position[0]) {
            read_row(*table, position[0], cells);
            if (!statement.where || matches(*statement.where, row)) {
                ++affected;
                for (std::size_t index = 0; index < destinations.size(); ++index) {
                    cells[destinations[index]] = evaluate(statement.assignments[index].value, row);
                }
            }
            builder.append(cells);
        }
        if (affected != 0)
            catalog_.put(statement.table, std::move(builder).finish());
        return changed(affected, table->row_count());
    }

    QueryResult operator()(Delete statement) const {
        const auto lock = catalog_.lock_writer();
        if (!statement.where) {
            auto scan = catalog_.open_scan(statement.table);
            TableBuilder builder(scan->schema());
            auto result = changed(scan->row_count());
            result.metrics.storage_bytes_read = scan->bytes_read();
            scan.reset();
            catalog_.put(statement.table, std::move(builder).finish());
            return result;
        }
        if (options_.max_scan_rows) {
            require_scan_budget(catalog_.open_scan(statement.table)->row_count());
        }
        const auto table = catalog_.load(statement.table);
        std::vector<Field> fields;
        add_fields(fields, *table, statement.table, 0);
        bind_where(statement.where, fields);
        TableBuilder builder(table->schema());
        std::vector<Value> cells(table->schema().size());
        std::array<std::size_t, 1> position{};
        const Row row{fields, position, {}, {}};
        std::size_t affected = 0;
        for (; position[0] < table->row_count(); ++position[0]) {
            if (matches(*statement.where, row)) {
                ++affected;
            } else {
                read_row(*table, position[0], cells);
                builder.append(cells);
            }
        }
        if (affected != 0)
            catalog_.put(statement.table, std::move(builder).finish());
        return changed(affected, table->row_count());
    }

    QueryResult operator()(ShowTables) const {
        QueryResult result;
        result.columns.push_back({"table", DataType::string});
        for (auto& name : catalog_.names()) {
            if (!append(result, {std::move(name)}))
                break;
        }
        return result;
    }

    QueryResult operator()(const Describe& describe) const {
        const auto scan = catalog_.open_scan(describe.table);
        QueryResult result;
        result.metrics.storage_bytes_read = scan->bytes_read();
        result.columns = {{"column", DataType::string},
                          {"type", DataType::string},
                          {"nullable", DataType::boolean}};
        for (const auto& column : scan->schema().columns()) {
            auto type = std::string(type_name(column.type));
            if (column.dimensions != 0)
                type += "(" + std::to_string(column.dimensions) + ")";

            if (!append(result, {column.name, std::move(type),
                                 column.nullable ? Boolean::true_value : Boolean::false_value}))
                break;
        }
        return result;
    }

  private:
    [[nodiscard]] QueryOptions source_options() const {
        auto source = options_;
        source.max_rows.reset();
        return source;
    }

    void require_scan_budget(std::size_t rows) const {
        if (options_.max_scan_rows && rows > *options_.max_scan_rows) {
            throw Error(ErrorCode::resource_limit, "query exceeded the row scan limit");
        }
    }

    bool append(QueryResult& result, std::vector<Value> row) const {
        if (options_.max_rows && result.rows.size() == *options_.max_rows) {
            result.truncated = true;
            return false;
        }
        result.rows.push_back(std::move(row));
        return true;
    }

    static void bind_where(std::optional<Expr>& where, std::span<const Field> fields) {
        if (where) {
            bind_expression(*where, fields);
            require_boolean(*where);
        }
    }

    Catalog& catalog_;
    const QueryOptions& options_;
};

} // namespace

struct Database::Impl {
    Impl() = default;
    explicit Impl(const std::filesystem::path& directory) : catalog(directory) {}
    ~Impl() { discard_transaction(); }

    [[nodiscard]] Catalog& active() {
        if (transaction)
            return *transaction;
        catalog.refresh();
        return catalog;
    }

    void discard_transaction() noexcept {
        transaction.reset();
        if (!staged.empty()) {
            std::error_code error;
            std::filesystem::remove_all(staged, error);
            staged.clear();
        }
        writer.reset();
    }

    QueryResult execute(Statement statement, const QueryOptions& options) {
        if (const auto* command = std::get_if<TransactionStatement>(&statement)) {
            if (*command == TransactionStatement::begin) {
                if (transaction)
                    sql_error("a transaction is already active");
                if (catalog.persistent()) {
                    writer = catalog.lock_writer();
                    try {
                        staged = catalog.stage_generation();
                        transaction = std::make_unique<Catalog>(staged);
                    } catch (...) {
                        discard_transaction();
                        throw;
                    }
                } else {
                    transaction = std::make_unique<Catalog>(catalog);
                }
            } else {
                if (!transaction)
                    sql_error("no transaction is active");
                if (*command == TransactionStatement::commit) {
                    if (catalog.persistent()) {
                        const auto publishing = std::exchange(staged, {});
                        // A sync error can occur after publication. Retain the generation in that case.
                        const auto committing = std::move(writer);
                        transaction.reset();
                        catalog.publish_generation(publishing);
                    } else {
                        catalog = std::move(*transaction);
                        transaction.reset();
                    }
                } else {
                    discard_transaction();
                }
            }
            return changed(0);
        }
        const auto statements = Statements(active(), options);
        return std::visit(
            [&](auto&& item) -> QueryResult {
                if constexpr (std::same_as<std::remove_cvref_t<decltype(item)>, TransactionStatement>)
                    sql_error("unexpected transaction statement");
                else
                    return statements(std::move(item));
            },
            std::move(statement));
    }

    std::mutex mutex;
    Catalog catalog;
    std::unique_ptr<FileLock> writer;
    std::filesystem::path staged;
    std::unique_ptr<Catalog> transaction;
};

Database::Database() : impl_(std::make_unique<Impl>()) {}

Database::Database(const std::filesystem::path& directory) try
    : impl_(std::make_unique<Impl>(directory)) {
} catch (const std::filesystem::filesystem_error& error) {
    throw Error(ErrorCode::database_io, error.what());
}

Database::~Database() = default;

QueryResult Database::execute(std::string_view sql, const QueryOptions& options) {
    if (options.threads == 0 || options.threads > 32)
        throw Error(ErrorCode::resource_limit, "query threads must be between 1 and 32");
    const auto start = std::chrono::steady_clock::now();
    auto statement = detail::parse_sql(sql);
    const std::scoped_lock lock(impl_->mutex);
    try {
        auto result = impl_->execute(std::move(statement), options);
        result.metrics.elapsed = std::chrono::steady_clock::now() - start;
        return result;
    } catch (const std::filesystem::filesystem_error& error) {
        throw Error(ErrorCode::database_io, error.what());
    }
}

QueryResult Database::execute_script(std::string_view sql, const QueryOptions& options) try {
    if (options.threads == 0 || options.threads > 32)
        throw Error(ErrorCode::resource_limit, "query threads must be between 1 and 32");
    const auto start = std::chrono::steady_clock::now();
    auto script = detail::parse_sql_script(sql);
    const std::scoped_lock lock(impl_->mutex);
    const auto already_active = impl_->transaction != nullptr;
    QueryResult result;
    try {
        for (auto& statement : script)
            result = impl_->execute(std::move(statement), options);
        if (!already_active && impl_->transaction)
            sql_error("a transaction opened by a script must end with COMMIT or ROLLBACK");
    } catch (...) {
        if (!already_active)
            impl_->discard_transaction();
        throw;
    }
    result.metrics.elapsed = std::chrono::steady_clock::now() - start;
    return result;
} catch (const std::filesystem::filesystem_error& error) {
    throw Error(ErrorCode::database_io, error.what());
}

std::size_t Database::import_csv(std::string_view name, const std::filesystem::path& path,
                                 const ImportOptions& options) {
    if (!detail::valid_table_name(name)) {
        sql_error("invalid table name. Use lowercase ASCII letters, digits, or underscores, "
                  "starting with a letter or underscore");
    }
    if (options.schema && options.all_text) {
        sql_error("an explicit schema cannot be combined with all-text import");
    }
    if (options.append && (options.replace || options.all_text))
        sql_error("append cannot be combined with replace or all-text import");
    const std::scoped_lock guard(impl_->mutex);
    try {
        auto& catalog = impl_->active();
        const auto lock = catalog.lock_writer();
        const auto exists = catalog.contains(name);
        if (exists && !options.replace && !options.append)
            sql_error("table '" + std::string(name) + "' already exists");
        if (!exists && options.append)
            sql_error("unknown table '" + std::string(name) + "'");
        if (!catalog.persistent() && !options.append) {
            auto table = detail::read_csv_file(path, options.schema ? &*options.schema : nullptr,
                                               !options.all_text);
            const auto rows = table.row_count();
            catalog.put(name, std::move(table));
            return rows;
        }
        std::optional<Schema> schema = options.schema;
        if (options.append) {
            const auto prior = catalog.open_scan(name);
            if (schema && !detail::same_schema(prior->schema(), *schema))
                throw Error(ErrorCode::schema_mismatch, "append uses the table's existing schema");
            schema = prior->schema();
        }
        std::size_t rows = 0;
        catalog.put_chunks(name, options.append, [&](const detail::ChunkConsumer& consume) {
            rows = detail::read_csv_chunks(path, schema ? &*schema : nullptr, !options.all_text,
                                           options.append, consume);
        });
        return rows;
    } catch (const std::filesystem::filesystem_error& error) {
        throw Error(ErrorCode::database_io, error.what());
    }
}

bool Database::migrate(std::string_view table) try {
    const std::scoped_lock guard(impl_->mutex);
    return impl_->active().migrate(table);
} catch (const std::filesystem::filesystem_error& error) {
    throw Error(ErrorCode::database_io, error.what());
}

void Database::verify() try {
    const std::scoped_lock guard(impl_->mutex);
    if (impl_->transaction)
        sql_error("finish the transaction before verifying the committed database");
    const auto writer = impl_->catalog.lock_writer();
    impl_->catalog.verify();
} catch (const std::filesystem::filesystem_error& error) {
    throw Error(ErrorCode::database_io, error.what());
}

void Database::backup(const std::filesystem::path& destination) try {
    const std::scoped_lock guard(impl_->mutex);
    if (impl_->transaction)
        sql_error("finish the transaction before backing up the committed database");
    impl_->catalog.backup(destination);
} catch (const std::filesystem::filesystem_error& error) {
    throw Error(ErrorCode::database_io, error.what());
}

} // namespace stratum
