#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace stratum {

/** A byte-sized Boolean that can be stored in a contiguous column. */
enum class Boolean : std::uint8_t {
    false_value, ///< Logical false.
    true_value,  ///< Logical true.
};

/** Logical types supported by schemas and their storage buffers. */
enum class DataType {
    int64,            ///< Signed 64-bit integer.
    double_precision, ///< Double-precision floating point.
    boolean,          ///< Byte-sized Boolean.
    string,           ///< Owned string of bytes.
};

/** Returns the spelling used by the CLI for a column type. */
[[nodiscard]] constexpr std::string_view type_name(DataType type) noexcept {
    switch (type) {
    case DataType::int64:
        return "int64";
    case DataType::double_precision:
        return "double";
    case DataType::boolean:
        return "bool";
    case DataType::string:
        return "string";
    }
    return "unknown";
}

/** Constrains typed access to the exact types held by column buffers. */
template <typename T>
concept ColumnValue = std::same_as<T, std::int64_t> || std::same_as<T, double> ||
                      std::same_as<T, Boolean> || std::same_as<T, std::string>;

/** Maps a concrete C++ column element to its Stratum type. */
template <ColumnValue T> [[nodiscard]] constexpr DataType data_type_of() noexcept {
    if constexpr (std::same_as<T, std::int64_t>) {
        return DataType::int64;
    } else if constexpr (std::same_as<T, double>) {
        return DataType::double_precision;
    } else if constexpr (std::same_as<T, Boolean>) {
        return DataType::boolean;
    } else {
        return DataType::string;
    }
}

/** An owned scalar, with std::monostate representing SQL NULL. */
using Value = std::variant<std::monostate, std::int64_t, double, Boolean, std::string>;

/** Reports whether a scalar represents SQL NULL. */
[[nodiscard]] inline bool is_null(const Value& value) noexcept {
    return std::holds_alternative<std::monostate>(value);
}

/** Returns the scalar type, or no type for NULL. */
[[nodiscard]] inline std::optional<DataType> value_type(const Value& value) {
    return std::visit(
        []<typename T>(const T&) -> std::optional<DataType> {
            if constexpr (ColumnValue<T>) {
                return data_type_of<T>();
            }
            return std::nullopt;
        },
        value);
}

} // namespace stratum
