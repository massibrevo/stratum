#include "db/catalog.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <system_error>
#include <utility>

namespace stratum::detail {
namespace {

constexpr std::string_view marker_name = "stratum.meta";
constexpr std::string_view marker_contents = "STRATUM DATABASE 1\n";
constexpr std::string_view lock_name = ".stratum-write";
constexpr std::string_view pending_name = "pending";
constexpr std::string_view table_extension = ".stbl";

void check_name(std::string_view name) {
    if (!valid_table_name(name)) {
        throw Error(ErrorCode::sql_semantic,
                    "invalid table name '" + std::string(name) +
                        "'. Use 1–63 lowercase ASCII letters, digits, or underscores, starting "
                        "with a letter or underscore");
    }
}

void write_marker(const std::filesystem::path& directory) {
    const auto temporary = directory / lock_name / pending_name;
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file << marker_contents;
    file.close();
    if (!file) {
        throw Error(ErrorCode::database_io, "could not initialize the database directory");
    }
    std::filesystem::rename(temporary, directory / marker_name);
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

WriteLock::WriteLock(const std::filesystem::path& directory) {
    if (directory.empty()) {
        return;
    }
    path_ = directory / lock_name;
    if (!std::filesystem::create_directory(path_)) {
        throw Error(ErrorCode::database_busy,
                    "database is busy. Another writer holds " + path_.string());
    }
}

WriteLock::~WriteLock() {
    if (!path_.empty()) {
        std::error_code error;
        std::filesystem::remove(path_ / pending_name, error);
        std::filesystem::remove(path_, error);
    }
}

Catalog::Catalog(const std::filesystem::path& directory)
    : directory_(std::filesystem::absolute(directory)) {
    if (directory.empty()) {
        throw Error(ErrorCode::database_io, "database directory cannot be empty");
    }
    std::filesystem::create_directories(directory_);
    const auto marker = directory_ / marker_name;
    if (!std::filesystem::exists(marker)) {
        const auto lock = lock_writer();
        if (!std::filesystem::exists(marker)) {
            for (const auto& entry : std::filesystem::directory_iterator(directory_)) {
                if (entry.path().filename() != lock_name) {
                    throw Error(ErrorCode::database_format,
                                "database directory is nonempty and has no Stratum marker");
                }
            }
            write_marker(directory_);
        }
    }
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(marker))) {
        throw Error(ErrorCode::database_format, "database marker must be an ordinary file");
    }
    std::ifstream input(marker, std::ios::binary);
    std::array<char, marker_contents.size()> contents{};
    if (!input.read(contents.data(), static_cast<std::streamsize>(contents.size())) ||
        std::string_view(contents.data(), contents.size()) != marker_contents ||
        input.peek() != std::char_traits<char>::eof()) {
        throw Error(ErrorCode::database_format, "unrecognized Stratum database version");
    }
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
        return std::make_shared<Table>(read_table(table_path(name)));
    } catch (const Error& error) {
        throw Error(error.code(), "table '" + std::string(name) + "': " + error.what());
    }
}

TableScan::TableScan(std::shared_ptr<const Table> memory) : memory_(std::move(memory)) {}

TableScan::TableScan(std::string_view name, const std::filesystem::path& path)
    : snapshot_(std::make_unique<TableSnapshot>(path)), name_(name) {}

const Schema& TableScan::schema() const {
    return memory_ ? memory_->schema() : snapshot_->summary().schema;
}

std::size_t TableScan::row_count() const {
    return memory_ ? memory_->row_count() : snapshot_->summary().rows;
}

const Column& TableScan::column(std::size_t index) const {
    if (memory_)
        return memory_->column(index);
    try {
        return snapshot_->column(index);
    } catch (const Error& error) {
        throw Error(error.code(), "table '" + name_ + "': " + error.what());
    }
}

std::uint64_t TableScan::bytes_read() const { return snapshot_ ? snapshot_->bytes_read() : 0; }

bool TableScan::projected_disk_reads() const { return snapshot_ && snapshot_->indexed(); }

bool TableScan::on_disk() const { return static_cast<bool>(snapshot_); }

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

void Catalog::put(std::string_view name, Table table) {
    if (directory_.empty()) {
        check_name(name);
        tables_.insert_or_assign(std::string(name), std::make_shared<Table>(std::move(table)));
        return;
    }
    const auto path = table_path(name);
    const auto temporary = directory_ / lock_name / pending_name;
    write_table(temporary, table);
    std::filesystem::rename(temporary, path);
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
}

} // namespace stratum::detail
