#pragma once

#include <concepts>
#include <cstdint>
#include <string>
#include <string_view>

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

} // namespace stratum
