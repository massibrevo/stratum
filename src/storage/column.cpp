#include "stratum/storage/column.hpp"

#include <utility>

namespace stratum {

Column::Column(Storage values) : data_(std::move(values)) {
    if (data_.valueless_by_exception()) {
        throw Error(ErrorCode::invalid_table, "a column must contain a typed buffer");
    }
}

// Construction and assignment preserve an active vector alternative.
DataType Column::type() const noexcept { // NOLINT(bugprone-exception-escape)
    return std::visit(
        []<typename T>(const std::vector<T>&) {
            if constexpr (std::same_as<T, std::int64_t>) {
                return DataType::int64;
            } else if constexpr (std::same_as<T, double>) {
                return DataType::double_precision;
            } else if constexpr (std::same_as<T, Boolean>) {
                return DataType::boolean;
            } else {
                return DataType::string;
            }
        },
        data_);
}

std::size_t Column::size() const noexcept { // NOLINT(bugprone-exception-escape)
    return std::visit([](const auto& values) { return values.size(); }, data_);
}

} // namespace stratum
