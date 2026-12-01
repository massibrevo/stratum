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
    /** Validates and takes ownership of a schema and its column buffers. */
    Table(Schema schema, std::vector<Column> columns);
    /** Deep-copies the schema and column buffers. */
    Table(const Table&) = default;
    /** Transfers ownership of the schema and column buffers. */
    Table(Table&&) noexcept = default;
    /** Replaces the table and invalidates borrowed references and views. */
    Table& operator=(Table other) noexcept;

    /** Borrows the table's schema. */
    [[nodiscard]] const Schema& schema() const& noexcept { return schema_; }
    const Schema& schema() const&& = delete;

    /** Returns the common length of the column buffers. */
    [[nodiscard]] std::size_t row_count() const noexcept;

    /** Borrows a column at a checked zero-based index. */
    [[nodiscard]] const Column& column(std::size_t index) const&;

    /** Borrows a column by exact name or throws if it is absent. */
    [[nodiscard]] const Column& column(std::string_view name) const&;
    const Column& column(std::size_t index) const&& = delete;
    const Column& column(std::string_view name) const&& = delete;

  private:
    Schema schema_;
    std::vector<Column> columns_;
};

} // namespace stratum
