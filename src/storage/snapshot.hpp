#pragma once

#include <filesystem>

#include "stratum/storage/table.hpp"

namespace stratum::detail {

struct TableSummary {
    Schema schema;
    std::size_t rows;
};

void write_table(const std::filesystem::path& path, const Table& table);
[[nodiscard]] Table read_table(const std::filesystem::path& path);
[[nodiscard]] TableSummary read_table_summary(const std::filesystem::path& path);

} // namespace stratum::detail
