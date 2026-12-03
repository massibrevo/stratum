#include "db/catalog.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <limits>
#include <system_error>
#include <utility>

#include "storage/builder.hpp"

namespace stratum::detail {
namespace {

constexpr std::string_view marker_name = "stratum.meta";
constexpr std::string_view marker_contents = "STRATUM DATABASE 1\n";
constexpr std::string_view generation_marker = "STRATUM DATABASE 2\n";
constexpr std::string_view generation_prefix = ".stratum-generation-";
constexpr std::string_view legacy_lock = ".stratum-write";
constexpr std::string_view lock_name = ".stratum.lock";
constexpr std::string_view pending_name = ".stratum.pending";
constexpr std::string_view table_extension = ".stbl";
constexpr std::string_view index_extension = ".svi";

void check_name(std::string_view name) {
    if (!valid_table_name(name)) {
        throw Error(ErrorCode::sql_semantic,
                    "invalid table name '" + std::string(name) +
                        "'. Use 1–63 lowercase ASCII letters, digits, or underscores, starting "
                        "with a letter or underscore");
    }
}

void write_marker(const std::filesystem::path& directory,
                  std::string_view contents = marker_contents) {
    const auto temporary = directory / pending_name;
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file << contents;
    file.close();
    if (!file) {
        throw Error(ErrorCode::database_io, "could not initialize the database directory");
    }
    publish_file(temporary, directory / marker_name);
}

template <typename Build>
IndexBuildResult stage_index(const std::filesystem::path& target, Build&& build) {
    const auto staged = target.parent_path() / ".stratum-index.pending";
    std::filesystem::remove(staged);
    try {
        const auto result = build(staged);
        if (result.visits != 0)
            publish_file(staged, target);
        return result;
    } catch (...) {
        std::error_code error;
        std::filesystem::remove(staged, error);
        throw;
    }
}

void split_table(const Table& table, const ChunkConsumer& consume) {
    if (table.row_count() <= 1) {
        consume(table);
        return;
    }
    TableBuilder builder(table.schema());
    std::vector<Value> row(table.schema().size());
    std::size_t bytes = 0;
    std::size_t count = 0;
    for (std::size_t index = 0; index < table.row_count(); ++index) {
        for (std::size_t column = 0; column < row.size(); ++column)
            row[column] = table.column(column).value_at(index);
        const auto size = row_memory(row);
        if (count != 0 &&
            (count == segment_rows || size > segment_bytes - std::min(bytes, segment_bytes))) {
            consume(std::move(builder).finish());
            builder = TableBuilder(table.schema());
            bytes = 0;
            count = 0;
        }
        builder.append(row);
        bytes += size;
        ++count;
    }
    consume(std::move(builder).finish());
}

} // namespace

bool valid_table_name(std::string_view name) noexcept {
    const auto letter = [](char value) { return value >= 'a' && value <= 'z'; };
    if (name.empty() || name.size() > 63 || (!letter(name[0]) && name[0] != '_')) {
        return false;
    }
    return std::ranges::all_of(name, [&](char value) {
        return letter(value) || value == '_' || (value >= '0' && value <= '9');
    });
}

std::unique_ptr<FileLock> Catalog::lock_writer() const {
    if (!persistent())
        return {};
    if (std::filesystem::exists(root_ / legacy_lock))
        throw Error(ErrorCode::database_busy, "database is busy. A legacy writer lock is present");
    auto lock = std::make_unique<FileLock>(root_ / lock_name);
    refresh();
    return lock;
}

Catalog::Catalog(const std::filesystem::path& directory)
    : root_(std::filesystem::absolute(directory)), directory_(root_) {
    if (directory.empty()) {
        throw Error(ErrorCode::database_io, "database directory cannot be empty");
    }
    if (std::filesystem::create_directories(directory_))
        sync_directory(directory_.parent_path());
    const auto marker = directory_ / marker_name;
    if (!std::filesystem::exists(marker)) {
        const FileLock lock(root_ / lock_name);
        if (!std::filesystem::exists(marker)) {
            for (const auto& entry : std::filesystem::directory_iterator(directory_)) {
                if (entry.path().filename() != lock_name &&
                    entry.path().filename() != pending_name) {
                    throw Error(ErrorCode::database_format,
                                "database directory is nonempty and has no Stratum marker");
                }
            }
            std::filesystem::remove(directory_ / pending_name);
            write_marker(directory_);
        }
    }
    refresh();
}

void Catalog::refresh() const {
    if (!persistent())
        return;
    const auto marker = root_ / marker_name;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(marker)))
        throw Error(ErrorCode::database_format, "database marker must be an ordinary file");
    std::ifstream input(marker, std::ios::binary);
    std::array<char, 128> contents{};
    input.read(contents.data(), static_cast<std::streamsize>(contents.size()));
    const std::string_view text(contents.data(), static_cast<std::size_t>(input.gcount()));
    if (text == marker_contents) {
        directory_ = root_;
        return;
    }
    if (!input.eof() || text.size() <= generation_marker.size() ||
        !text.starts_with(generation_marker) || !text.ends_with('\n'))
        throw Error(ErrorCode::database_format, "unrecognized Stratum database version");
    const auto name = text.substr(generation_marker.size(), text.size() - generation_marker.size() - 1);
    if (!name.starts_with(generation_prefix) || name.size() == generation_prefix.size() ||
        !std::ranges::all_of(name.substr(generation_prefix.size()),
                             [](char digit) { return digit >= '0' && digit <= '9'; }))
        throw Error(ErrorCode::database_format, "invalid database generation");
    const auto generation = root_ / name;
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(generation)))
        throw Error(ErrorCode::database_format, "committed database generation is missing");
    directory_ = generation;
}

std::filesystem::path Catalog::stage_generation() const {
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto staged = root_ / (std::string(generation_prefix) +
                                 std::to_string(static_cast<std::uint64_t>(ticks)));
    if (!std::filesystem::create_directory(staged))
        throw Error(ErrorCode::database_io, "transaction staging directory already exists");
    try {
        const auto link_file = [](const auto& source, const auto& target) {
            if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(source)))
                throw Error(ErrorCode::database_format, "transaction source must be an ordinary file");
            std::filesystem::create_hard_link(source, target);
        };
        link_file(directory_ / marker_name, staged / marker_name);
        for (const auto& name : names()) {
            const auto source = table_path(name);
            link_file(source, staged / source.filename());
            const auto scan = open_scan(name);
            if (const auto* segmented = scan->segmented()) {
                std::filesystem::create_directory(staged / segment_directory);
                for (const auto& segment : segmented->manifest().blocks) {
                    const auto target = segment_path(staged, segment);
                    if (!std::filesystem::exists(target))
                        link_file(segment_path(directory_, segment), target);
                }
            }
        }
        for (const auto& name : index_names()) {
            const auto source = index_path(name);
            link_file(source, staged / source.filename());
        }
        if (std::filesystem::exists(staged / segment_directory))
            sync_directory(staged / segment_directory);
        sync_directory(staged);
        sync_directory(root_);
        return staged;
    } catch (...) {
        std::error_code error;
        std::filesystem::remove_all(staged, error);
        throw;
    }
}

void Catalog::publish_generation(const std::filesystem::path& staged) const {
    const auto contents = std::string(generation_marker) + staged.filename().string() + '\n';
    write_marker(root_, contents);
}

std::filesystem::path Catalog::table_path(std::string_view name) const {
    check_name(name);
    return directory_ / (std::string(name) + std::string(table_extension));
}

bool Catalog::contains(std::string_view name) const {
    check_name(name);
    if (directory_.empty()) {
        return tables_.contains(name);
    }
    const auto status = std::filesystem::symlink_status(table_path(name));
    if (std::filesystem::exists(status) && !std::filesystem::is_regular_file(status)) {
        throw Error(ErrorCode::database_format,
                    "table '" + std::string(name) + "' is not a regular file");
    }
    return std::filesystem::exists(status);
}

std::shared_ptr<const Table> Catalog::load(std::string_view name) const {
    if (!contains(name)) {
        throw Error(ErrorCode::sql_semantic, "unknown table '" + std::string(name) + "'");
    }
    if (directory_.empty()) {
        return tables_.find(name)->second;
    }
    try {
        const auto path = table_path(name);
        if (!is_segmented(path))
            return std::make_shared<Table>(read_table(path));
        SegmentedTable table(path);
        TableBuilder builder(table.manifest().schema, table.manifest().rows());
        std::vector<Value> row(table.manifest().schema.size());
        for (std::size_t index = 0; index < table.manifest().rows(); ++index) {
            for (std::size_t column = 0; column < row.size(); ++column)
                row[column] = table.value(column, index);
            builder.append(row);
        }
        return std::make_shared<Table>(std::move(builder).finish());
    } catch (const Error& error) {
        throw Error(error.code(), "table '" + std::string(name) + "': " + error.what());
    }
}

TableScan::TableScan(std::shared_ptr<const Table> memory) : memory_(std::move(memory)) {}

TableScan::TableScan(std::string_view name, const std::filesystem::path& path) : name_(name) {
    if (is_segmented(path)) {
        segmented_ = std::make_unique<SegmentedTable>(path);
        return;
    }
    try {
        snapshot_ = std::make_unique<TableSnapshot>(path);
    } catch (const Error& error) {
        // A writer may have atomically migrated the file after the first signature read.
        if (error.code() != ErrorCode::database_format || !is_segmented(path))
            throw;
        segmented_ = std::make_unique<SegmentedTable>(path);
        return;
    }
    loaded_.resize(snapshot_->summary().schema.size());
}

const Schema& TableScan::schema() const {
    if (segmented_)
        return segmented_->manifest().schema;
    return memory_ ? memory_->schema() : snapshot_->summary().schema;
}

std::size_t TableScan::row_count() const {
    if (segmented_)
        return segmented_->manifest().rows();
    return memory_ ? memory_->row_count() : snapshot_->summary().rows;
}

const Column& TableScan::column(std::size_t index) const {
    if (memory_)
        return memory_->column(index);
    try {
        if (memory_limit_ && !loaded_[index]) {
            const auto bytes = snapshot_->column_memory(index);
            if (bytes > *memory_limit_ - decoded_)
                throw Error(ErrorCode::resource_limit,
                            "query exceeded the memory budget reading a legacy table");
            decoded_ += bytes;
            if (snapshot_->indexed())
                loaded_[index] = true;
            else
                std::fill(loaded_.begin(), loaded_.end(), true);
        }
        return snapshot_->column(index);
    } catch (const Error& error) {
        throw Error(error.code(), "table '" + name_ + "': " + error.what());
    }
}

Value TableScan::value(std::size_t column, std::size_t row) const {
    if (!segmented_)
        return this->column(column).value_at(row);
    try {
        return segmented_->value(column, row);
    } catch (const Error& error) {
        throw Error(error.code(), "table '" + name_ + "': " + error.what());
    }
}

void TableScan::limit(std::optional<std::size_t> bytes) {
    memory_limit_ = bytes;
    if (segmented_)
        segmented_->limit(bytes);
}

void TableScan::verify() const {
    if (segmented_)
        segmented_->verify();
    else if (snapshot_)
        for (std::size_t index = 0; index < schema().size(); ++index)
            (void)snapshot_->column(index);
}

std::uint64_t TableScan::bytes_read() const {
    if (segmented_)
        return segmented_->bytes_read();
    return snapshot_ ? snapshot_->bytes_read() : 0;
}

bool TableScan::projected_disk_reads() const {
    return segmented_ || (snapshot_ && snapshot_->indexed());
}

bool TableScan::on_disk() const { return snapshot_ || segmented_; }

std::shared_ptr<TableScan> Catalog::open_scan(std::string_view name) const {
    if (!contains(name)) {
        throw Error(ErrorCode::sql_semantic, "unknown table '" + std::string(name) + "'");
    }
    if (directory_.empty())
        return std::make_shared<TableScan>(tables_.find(name)->second);
    try {
        return std::make_shared<TableScan>(name, table_path(name));
    } catch (const Error& error) {
        throw Error(error.code(), "table '" + std::string(name) + "': " + error.what());
    }
}

std::vector<std::string> Catalog::names() const {
    std::vector<std::string> result;
    if (directory_.empty()) {
        result.reserve(tables_.size());
        for (const auto& [name, table] : tables_) {
            result.push_back(name);
        }
        return result;
    }
    for (const auto& entry : std::filesystem::directory_iterator(directory_)) {
        const auto path = entry.path();
        if (path.extension() == table_extension &&
            std::filesystem::is_regular_file(entry.symlink_status())) {
            auto name = path.stem().string();
            if (valid_table_name(name)) {
                result.push_back(std::move(name));
            }
        }
    }
    std::ranges::sort(result);
    return result;
}

std::filesystem::path Catalog::index_path(std::string_view name) const {
    check_name(name);
    if (!persistent())
        throw Error(ErrorCode::sql_semantic, "vector indexes require a persistent database");
    return directory_ / (std::string(name) + std::string(index_extension));
}

std::vector<std::string> Catalog::index_names() const {
    std::vector<std::string> names;
    if (!persistent())
        return names;
    for (const auto& entry : std::filesystem::directory_iterator(directory_)) {
        const auto& path = entry.path();
        if (path.extension() == index_extension && valid_table_name(path.stem().string()))
            names.push_back(path.stem().string());
    }
    std::ranges::sort(names);
    return names;
}

std::unique_ptr<VectorIndex> Catalog::open_index(std::string_view name, std::size_t memory) const {
    const auto path = index_path(name);
    const auto status = std::filesystem::symlink_status(path);
    if (!std::filesystem::exists(status))
        throw Error(ErrorCode::sql_semantic, "unknown vector index '" + std::string(name) + "'");
    if (!std::filesystem::is_regular_file(status))
        throw Error(ErrorCode::database_format, "vector index must be an ordinary file");
    return std::make_unique<VectorIndex>(path, memory);
}

IndexBuildResult Catalog::create_index(std::string_view name, std::string_view table,
                                       std::string_view column, VectorMetric metric,
                                       std::size_t lists, bool replace, std::size_t memory,
                                       std::optional<std::size_t> max_scan_rows) {
    const auto lock = lock_writer();
    const auto target = index_path(name);
    const auto status = std::filesystem::symlink_status(target);
    if (std::filesystem::exists(status)) {
        if (!std::filesystem::is_regular_file(status))
            throw Error(ErrorCode::database_format, "vector index must be an ordinary file");
        if (!replace)
            throw Error(ErrorCode::sql_semantic,
                        "index already exists. Use CREATE OR REPLACE INDEX");
    }
    const auto source = open_scan(table);
    const auto* segmented = source->segmented();
    const auto col = source->schema().find(column);
    if (!col)
        throw Error(ErrorCode::sql_semantic,
                    "unknown vector index column '" + std::string(column) + "'");
    if (!segmented)
        throw Error(ErrorCode::sql_semantic, "IVF requires a segmented table");
    if (max_scan_rows && source->row_count() > *max_scan_rows / 2)
        throw Error(ErrorCode::resource_limit, "query exceeded the row scan limit");
    source->limit(memory / 4);

    return stage_index(target, [&](const auto& staged) {
        return write_vector_index(staged, table, *col, segmented->manifest(), metric, lists,
                                  memory, [&](std::size_t row) { return source->value(*col, row); });
    });
}

IndexBuildResult Catalog::refresh_index(std::string_view name, std::size_t memory,
                                        std::optional<std::size_t> max_scan_rows) {
    const auto lock = lock_writer();
    const auto index = open_index(name, memory);
    const auto source = open_scan(index->table());
    const auto column = source->schema().find(index->column());
    const auto* segmented = source->segmented();
    if (!column || !segmented)
        throw Error(ErrorCode::sql_semantic,
                    "vector index is stale. Rebuild it with CREATE OR REPLACE INDEX");
    source->limit(memory / 4);
    return stage_index(index_path(name), [&](const auto& staged) {
        return index->refresh(staged, segmented->manifest(), memory,
                              max_scan_rows.value_or(std::numeric_limits<std::size_t>::max()),
                              [&](std::size_t row) { return source->value(*column, row); });
    });
}

void Catalog::drop_index(std::string_view name, bool if_exists) {
    const auto lock = lock_writer();
    const auto path = index_path(name);
    const auto status = std::filesystem::symlink_status(path);
    if (!std::filesystem::exists(status)) {
        if (if_exists)
            return;
        throw Error(ErrorCode::sql_semantic, "unknown vector index '" + std::string(name) + "'");
    }
    if (!std::filesystem::is_regular_file(status))
        throw Error(ErrorCode::database_format, "vector index must be an ordinary file");
    std::filesystem::remove(path);
    sync_directory(directory_);
}

void Catalog::put(std::string_view name, Table table) {
    if (!persistent()) {
        check_name(name);
        tables_.insert_or_assign(std::string(name), std::make_shared<Table>(std::move(table)));
        return;
    }
    put_chunks(name, false, [&](const ChunkConsumer& consume) { split_table(table, consume); });
}

void Catalog::append(std::string_view name, Table table) {
    put_chunks(name, true, [&](const ChunkConsumer& consume) { split_table(table, consume); });
}

void Catalog::put_chunks(std::string_view name, bool append, const ChunkProducer& produce) {
    if (!persistent()) {
        std::optional<TableBuilder> builder;
        if (append)
            builder.emplace(*load(name), 0);
        produce([&](Table block) {
            if (!builder)
                builder.emplace(block.schema());
            std::vector<Value> row(block.schema().size());
            for (std::size_t index = 0; index < block.row_count(); ++index) {
                for (std::size_t column = 0; column < row.size(); ++column)
                    row[column] = block.column(column).value_at(index);
                builder->append(row);
            }
        });
        if (builder)
            put(name, std::move(*builder).finish());
        return;
    }
    const auto path = table_path(name);
    std::filesystem::remove(directory_ / pending_name);
    std::optional<SegmentWriter> writer;
    if (append) {
        if (!contains(name))
            throw Error(ErrorCode::sql_semantic, "unknown table '" + std::string(name) + "'");
        if (is_segmented(path)) {
            writer.emplace(path, read_manifest(path));
        } else {
            const auto old = read_table(path);
            writer.emplace(path, Manifest{old.schema(), {}});
            split_table(old, [&](const Table& block) { writer->add(block); });
        }
    }
    produce([&](Table block) {
        if (!writer)
            writer.emplace(path, Manifest{block.schema(), {}});
        writer->add(block);
    });
    if (writer)
        writer->commit();
}

bool Catalog::migrate(std::string_view name) {
    const auto lock = lock_writer();
    if (!persistent())
        throw Error(ErrorCode::database_io, "migration requires a persistent database");
    if (!contains(name))
        throw Error(ErrorCode::sql_semantic, "unknown table '" + std::string(name) + "'");
    const auto path = table_path(name);
    if (is_segmented(path))
        return false;
    put(name, read_table(path));
    return true;
}

void Catalog::verify() const {
    for (const auto& name : names())
        open_scan(name)->verify();
    for (const auto& name : index_names())
        open_index(name)->verify();
}

void Catalog::backup(const std::filesystem::path& destination) const {
    if (!persistent() || destination.empty())
        throw Error(ErrorCode::database_io,
                    "backup requires a persistent database and a destination");
    const auto lock = lock_writer();
    const auto target = std::filesystem::weakly_canonical(std::filesystem::absolute(destination));
    const auto relative = target.lexically_relative(std::filesystem::canonical(root_));
    if ((!relative.empty() && *relative.begin() != "..") ||
        std::filesystem::exists(std::filesystem::symlink_status(destination)))
        throw Error(ErrorCode::database_io,
                    "backup destination must be a new directory outside the database");
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    auto temporary = target.parent_path() / (".stratum-backup-" + std::to_string(ticks));
    if (!std::filesystem::create_directory(temporary))
        throw Error(ErrorCode::database_io, "backup staging directory already exists");
    try {
        const auto copy = [&](const auto& source, const auto& output) {
            std::filesystem::copy_file(source, output);
            sync_file(output);
        };
        copy(directory_ / marker_name, temporary / marker_name);
        for (const auto& name : names()) {
            const auto table = open_scan(name);
            copy(table_path(name), temporary / table_path(name).filename());
            if (const auto* segmented = table->segmented()) {
                std::filesystem::create_directory(temporary / segment_directory);
                for (const auto& segment : segmented->manifest().blocks) {
                    const auto output = segment_path(temporary, segment);
                    if (!std::filesystem::exists(output))
                        copy(segment_path(directory_, segment), output);
                }
            }
        }
        Catalog(temporary).verify();
        if (std::filesystem::exists(temporary / segment_directory))
            sync_directory(temporary / segment_directory);
        sync_directory(temporary);
        if (std::filesystem::exists(std::filesystem::symlink_status(target)))
            throw Error(ErrorCode::database_io, "backup destination already exists");
        std::filesystem::rename(temporary, target);
        sync_directory(target.parent_path());
    } catch (...) {
        std::error_code error;
        std::filesystem::remove_all(temporary, error);
        throw;
    }
}

void Catalog::drop(std::string_view name) {
    if (directory_.empty()) {
        check_name(name);
        tables_.erase(std::string(name));
        return;
    }
    if (!std::filesystem::remove(table_path(name))) {
        throw Error(ErrorCode::sql_semantic, "unknown table '" + std::string(name) + "'");
    }
    sync_directory(directory_);
}

} // namespace stratum::detail
