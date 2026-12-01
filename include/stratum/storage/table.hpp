#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

#include "stratum/storage/column.hpp"
#include "stratum/storage/schema.hpp"

namespace stratum {

/** Owns a schema and its columns. All columns have the same number of rows. */
class Table {
  public:
    Table(Schema schema, std::vector<Column> columns);
    Table(const Table&) = default;
    Table(Table&&) noexcept = default;
    Table& operator=(Table other) noexcept;

    [[nodiscard]] const Schema& schema() const& noexcept { return schema_; }
    const Schema& schema() const&& = delete;

    [[nodiscard]] std::size_t row_count() const noexcept;
    [[nodiscard]] const Column& column(std::size_t index) const&;
    [[nodiscard]] const Column& column(std::string_view name) const&;
    const Column& column(std::size_t index) const&& = delete;
    const Column& column(std::string_view name) const&& = delete;

  private:
    Schema schema_;
    std::vector<Column> columns_;
};

} // namespace stratum
