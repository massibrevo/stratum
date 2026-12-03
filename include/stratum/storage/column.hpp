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
    /** The concrete vectors a column can own. */
    using Storage =
        std::variant<std::vector<std::int64_t>, std::vector<double>, std::vector<Boolean>,
                     std::vector<std::string>, std::vector<DenseVector>>;

    /** Creates a column that owns the supplied vector. */
    explicit Column(Storage values);

    /** Takes a bitmap in which bit n is set when row n is present. */
    Column(Storage values, std::vector<std::uint8_t> validity);

    /** Copies both the values and the bitmap. */
    Column(const Column&) = default;
    /** Transfers ownership of the values and bitmap. */
    Column(Column&&) noexcept = default;
    /** Replaces values and validity together. */
    Column& operator=(Column other) noexcept;

    /** Returns the logical type of the active vector. */
    [[nodiscard]] DataType type() const noexcept;

    /** Returns the number of values in the column. */
    [[nodiscard]] std::size_t size() const noexcept;

    /** Borrows the packed bitmap. An empty bitmap denotes an entirely present column. */
    [[nodiscard]] std::span<const std::uint8_t> validity() const& noexcept { return validity_; }
    std::span<const std::uint8_t> validity() const&& = delete;

    /** Checks whether the row at this index is NULL. */
    [[nodiscard]] bool null_at(std::size_t index) const;

    /** Copies a value out of the column, including NULL. */
    [[nodiscard]] Value value_at(std::size_t index) const;

    /** Borrows storage. Check the bitmap before reading a value at a nullable position. */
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
        if (null_at(index)) {
            throw Error(ErrorCode::null_value, "row index " + std::to_string(index) + " is NULL");
        }
        return data[index];
    }

    template <ColumnValue T> const T& at(std::size_t index) const&& = delete;

  private:
    Storage data_;
    std::vector<std::uint8_t> validity_;
};

} // namespace stratum
