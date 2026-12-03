#include "stratum/storage/schema.hpp"

#include <unordered_set>
#include <utility>

#include "stratum/error.hpp"

namespace stratum {

Schema::Schema(std::vector<ColumnDefinition> columns) : columns_(std::move(columns)) {
    if (columns_.empty()) {
        throw Error(ErrorCode::invalid_schema, "a schema must contain at least one column");
    }

    std::unordered_set<std::string_view> names;
    names.reserve(columns_.size());
    for (const auto& column : columns_) {
        if (column.name.empty()) {
            throw Error(ErrorCode::invalid_schema, "column names cannot be empty");
        }
        if (!names.insert(column.name).second) {
            throw Error(ErrorCode::invalid_schema, "duplicate column name '" + column.name + "'");
        }
        if (column.dimensions > max_vector_dimensions ||
            (column.dimensions != 0 && column.type != DataType::vector)) {
            throw Error(ErrorCode::invalid_schema,
                        "invalid dimensions for column '" + column.name + "'");
        }
        if (type_name(column.type) == "unknown") {
            throw Error(ErrorCode::invalid_schema, "unknown type for column '" + column.name + "'");
        }
    }
}

Schema& Schema::operator=(Schema other) noexcept {
    columns_.swap(other.columns_);
    return *this;
}

std::optional<std::size_t> Schema::find(std::string_view name) const noexcept {
    for (std::size_t index = 0; index < columns_.size(); ++index) {
        if (columns_[index].name == name) {
            return index;
        }
    }
    return std::nullopt;
}

} // namespace stratum
