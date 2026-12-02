#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>

#include "stratum/storage/table.hpp"

namespace stratum::detail {

struct TableSummary {
    Schema schema;
    std::size_t rows;
};

// Keeps the file opened while binding and reading columns, even across a replacement.
class TableSnapshot {
  public:
    explicit TableSnapshot(const std::filesystem::path& path);
    ~TableSnapshot();
    TableSnapshot(const TableSnapshot&) = delete;
    TableSnapshot& operator=(const TableSnapshot&) = delete;

    [[nodiscard]] const TableSummary& summary() const;
    [[nodiscard]] const Column& column(std::size_t index);
    [[nodiscard]] std::uint64_t bytes_read() const;
    [[nodiscard]] bool indexed() const;
    [[nodiscard]] bool checksummed() const;
    [[nodiscard]] std::uint64_t column_memory(std::size_t index) const;
    [[nodiscard]] Table materialize() &&;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

void write_table(const std::filesystem::path& path, const Table& table, bool checksummed = false);
[[nodiscard]] Table read_table(const std::filesystem::path& path);

} // namespace stratum::detail
