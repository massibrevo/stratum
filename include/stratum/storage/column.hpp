#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "stratum/error.hpp"
#include "stratum/types.hpp"

namespace stratum {

/** Owns a contiguous, homogeneous buffer. String payloads are owned by their elements. */
class Column {
  public:
    using Storage = std::variant<std::vector<std::int64_t>, std::vector<double>,
                                 std::vector<Boolean>, std::vector<std::string>>;

    explicit Column(Storage values);

    [[nodiscard]] DataType type() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;

    /** Borrows storage until this column is destroyed, moved from, or assigned to. */
    template <ColumnValue T> [[nodiscard]] std::span<const T> values() const& {
        const auto* values = std::get_if<std::vector<T>>(&data_);
        if (values == nullptr) {
            throw Error(ErrorCode::type_mismatch, "requested a different value type from a " +
                                                      std::string(type_name(type())) + " column");
        }
        return *values;
    }

    template <ColumnValue T> std::span<const T> values() const&& = delete;

    /** Access one element with type and bounds checks. */
    template <ColumnValue T> [[nodiscard]] const T& at(std::size_t index) const& {
        const auto data = values<T>();
        if (index >= data.size()) {
            throw Error(ErrorCode::out_of_range,
                        "row index " + std::to_string(index) + " is out of range");
        }
        return data[index];
    }

    template <ColumnValue T> const T& at(std::size_t index) const&& = delete;

  private:
    Storage data_;
};

} // namespace stratum
