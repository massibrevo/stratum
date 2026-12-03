#include "storage/builder.hpp"

#include <cmath>
#include <limits>
#include <utility>

namespace stratum::detail {

Column::Storage empty_storage(DataType type) {
    switch (type) {
    case DataType::int64:
        return std::vector<std::int64_t>{};
    case DataType::double_precision:
        return std::vector<double>{};
    case DataType::boolean:
        return std::vector<Boolean>{};
    case DataType::string:
        return std::vector<std::string>{};
    case DataType::vector:
        return std::vector<DenseVector>{};
    }
    throw Error(ErrorCode::invalid_schema, "unknown column type");
}

TableBuilder::TableBuilder(Schema schema, std::size_t capacity)
    : schema_(std::move(schema)), validity_(schema_.size()) {
    data_.reserve(schema_.size());
    for (const auto& definition : schema_.columns()) {
        auto buffer = empty_storage(definition.type);
        std::visit([&](auto& values) { values.reserve(capacity); }, buffer);
        data_.push_back(std::move(buffer));
    }
}

TableBuilder::TableBuilder(const Table& table, std::size_t extra_capacity)
    : schema_(table.schema()) {
    rows_ = table.row_count();
    if (extra_capacity > std::numeric_limits<std::size_t>::max() - rows_) {
        throw Error(ErrorCode::constraint, "table has too many rows");
    }
    data_.reserve(schema_.size());
    validity_.reserve(schema_.size());
    for (std::size_t index = 0; index < schema_.size(); ++index) {
        const auto& column = table.column(index);
        auto buffer = empty_storage(column.type());
        std::visit(
            [&]<typename T>(std::vector<T>& target) {
                target.reserve(rows_ + extra_capacity);
                const auto source = column.values<T>();
                target.insert(target.end(), source.begin(), source.end());
            },
            buffer);
        data_.push_back(std::move(buffer));
        const auto bits = column.validity();
        validity_.emplace_back(bits.begin(), bits.end());
    }
}

void TableBuilder::append(std::span<const Value> row) {
    if (row.size() != data_.size()) {
        throw Error(ErrorCode::constraint, "inserted row has the wrong number of values");
    }
    const auto columns = schema_.columns();
    const auto bit = static_cast<std::uint8_t>(1U << (rows_ % 8));
    for (std::size_t index = 0; index < row.size(); ++index) {
        auto& bitmap = validity_[index];
        const auto& cell = row[index];
        const auto& definition = columns[index];
        if (is_null(cell)) {
            if (!definition.nullable) {
                throw Error(ErrorCode::constraint,
                            "column '" + definition.name + "' does not allow NULL");
            }
            if (bitmap.empty()) {
                bitmap.resize(rows_ / 8, 0xFF);
                bitmap.push_back(static_cast<std::uint8_t>(bit - 1U));
            } else if (rows_ % 8 == 0) {
                bitmap.push_back(0);
            }
            std::visit([](auto& values) { values.emplace_back(); }, data_[index]);
            continue;
        }
        if (!bitmap.empty()) {
            if (rows_ % 8 == 0) {
                bitmap.push_back(0);
            }
            bitmap.back() |= bit;
        }
        std::visit(
            [&]<typename T>(std::vector<T>& values) {
                if (const auto* typed = std::get_if<T>(&cell)) {
                    if constexpr (std::same_as<T, DenseVector>) {
                        if (typed->elements().empty() ||
                            (definition.dimensions != 0 &&
                             typed->elements().size() != definition.dimensions)) {
                            throw Error(ErrorCode::constraint,
                                        "wrong vector dimensions for column '" + definition.name +
                                            "'");
                        }
                    }
                    values.push_back(*typed);
                    return;
                }
                if constexpr (std::same_as<T, double>) {
                    if (const auto* whole = std::get_if<std::int64_t>(&cell)) {
                        values.push_back(static_cast<double>(*whole));
                        return;
                    }
                }
                throw Error(ErrorCode::constraint, "column '" + definition.name + "' expects " +
                                                       std::string(type_name(definition.type)));
            },
            data_[index]);
    }
    ++rows_;
}

Table TableBuilder::finish() && {
    std::vector<Column> columns;
    columns.reserve(data_.size());
    for (std::size_t index = 0; index < data_.size(); ++index) {
        columns.emplace_back(std::move(data_[index]), std::move(validity_[index]));
    }
    return Table(std::move(schema_), std::move(columns));
}

} // namespace stratum::detail
