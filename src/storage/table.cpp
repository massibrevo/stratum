#include "stratum/storage/table.hpp"

#include <string>
#include <utility>

namespace stratum {

Table::Table(Schema schema, std::vector<Column> columns)
    : schema_(std::move(schema)), columns_(std::move(columns)) {
    if (schema_.size() == 0 || columns_.size() != schema_.size()) {
        throw Error(ErrorCode::invalid_table, "column count does not match a nonempty schema");
    }
    const auto rows = row_count();
    const auto definitions = schema_.columns();
    for (std::size_t index = 0; index < columns_.size(); ++index) {
        if (columns_[index].type() != definitions[index].type) {
            throw Error(ErrorCode::invalid_table,
                        "type mismatch for column '" + definitions[index].name + "'");
        }
        if (columns_[index].size() != rows) {
            throw Error(ErrorCode::invalid_table,
                        "row count mismatch for column '" + definitions[index].name + "'");
        }
        if (definitions[index].dimensions != 0) {
            const auto vectors = columns_[index].values<DenseVector>();
            for (std::size_t row = 0; row < vectors.size(); ++row) {
                if (!columns_[index].null_at(row) &&
                    vectors[row].elements().size() != definitions[index].dimensions) {
                    throw Error(ErrorCode::constraint, "wrong vector dimensions for column '" +
                                                           definitions[index].name + "'");
                }
            }
        }
        if (!definitions[index].nullable && !columns_[index].validity().empty()) {
            throw Error(ErrorCode::constraint,
                        "column '" + definitions[index].name + "' does not allow NULL");
        }
    }
}

Table& Table::operator=(Table other) noexcept {
    schema_ = std::move(other.schema_);
    columns_.swap(other.columns_);
    return *this;
}

std::size_t Table::row_count() const noexcept {
    return columns_.empty() ? 0 : columns_.front().size();
}

const Column& Table::column(std::size_t index) const& {
    if (index >= columns_.size()) {
        throw Error(ErrorCode::out_of_range,
                    "column index " + std::to_string(index) + " is out of range");
    }
    return columns_[index];
}

const Column& Table::column(std::string_view name) const& {
    const auto index = schema_.find(name);
    if (!index) {
        throw Error(ErrorCode::out_of_range, "unknown column '" + std::string(name) + "'");
    }
    return column(*index);
}

} // namespace stratum
