#include "stratum/storage/column.hpp"

#include <bit>
#include <utility>

namespace stratum {

Column::Column(Storage values) : Column(std::move(values), {}) {}

Column::Column(Storage values, std::vector<std::uint8_t> validity)
    : data_(std::move(values)), validity_(std::move(validity)) {
    if (data_.valueless_by_exception()) {
        throw Error(ErrorCode::invalid_table, "a column must contain a typed buffer");
    }
    if (!validity_.empty()) {
        const auto rows = size();
        const auto extra = rows % 8;
        if (validity_.size() != rows / 8 + (extra != 0) ||
            (extra != 0 && (validity_.back() >> extra) != 0)) {
            throw Error(ErrorCode::invalid_table, "invalid column validity bitmap");
        }
        std::size_t present = 0;
        for (const auto byte : validity_) {
            present += static_cast<std::size_t>(std::popcount(byte));
        }
        if (present == rows) {
            validity_.clear();
        }
    }
    if (const auto* vectors = std::get_if<std::vector<DenseVector>>(&data_)) {
        for (std::size_t row = 0; row < vectors->size(); ++row) {
            if (!null_at(row) && (*vectors)[row].elements().empty()) {
                throw Error(ErrorCode::invalid_table, "a present vector cannot be empty");
            }
        }
    }
}

Column& Column::operator=(Column other) noexcept {
    data_.swap(other.data_);
    validity_.swap(other.validity_);
    return *this;
}

// Construction and assignment preserve an active vector alternative.
DataType Column::type() const noexcept { // NOLINT(bugprone-exception-escape)
    return std::visit([]<typename T>(const std::vector<T>&) { return data_type_of<T>(); }, data_);
}

std::size_t Column::size() const noexcept { // NOLINT(bugprone-exception-escape)
    return std::visit([](const auto& values) { return values.size(); }, data_);
}

bool Column::null_at(std::size_t index) const {
    if (index >= size()) {
        throw Error(ErrorCode::out_of_range,
                    "row index " + std::to_string(index) + " is out of range");
    }
    return !validity_.empty() && (validity_[index / 8] & (1U << (index % 8))) == 0;
}

Value Column::value_at(std::size_t index) const {
    return std::visit(
        [&](const auto& values) -> Value {
            if (index >= values.size()) {
                throw Error(ErrorCode::out_of_range,
                            "row index " + std::to_string(index) + " is out of range");
            }
            if (!validity_.empty() && (validity_[index / 8] & (1U << (index % 8))) == 0) {
                return {};
            }
            return values[index];
        },
        data_);
}

} // namespace stratum
