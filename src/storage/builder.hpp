#pragma once

#include <span>

#include "stratum/storage/table.hpp"

namespace stratum::detail {

/** Builds typed columns privately before publishing an immutable table. */
class TableBuilder {
  public:
    explicit TableBuilder(Schema schema, std::size_t capacity = 0);
    explicit TableBuilder(const Table& table, std::size_t extra_capacity);

    void append(std::span<const Value> row);
    [[nodiscard]] Table finish() &&;

  private:
    Schema schema_;
    std::vector<Column::Storage> data_;
    std::vector<std::vector<std::uint8_t>> validity_;
    std::size_t rows_ = 0;
};

[[nodiscard]] Column::Storage empty_storage(DataType type);

} // namespace stratum::detail
