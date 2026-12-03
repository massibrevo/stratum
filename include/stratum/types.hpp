#pragma once

#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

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
    vector,           ///< Dense vector of finite double-precision numbers.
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
    case DataType::vector:
        return "vector";
    }
    return "unknown";
}

inline constexpr std::size_t max_vector_dimensions = 16384;

/** An immutable dense vector. Copies share the component buffer. */
class DenseVector {
  public:
    /** Creates the empty placeholder used for NULL vector cells. */
    DenseVector() = default;
    /** Takes a nonempty buffer of finite components. */
    explicit DenseVector(std::vector<double> elements);

    [[nodiscard]] std::span<const double> elements() const noexcept;
    [[nodiscard]] bool operator==(const DenseVector& other) const noexcept;
    [[nodiscard]] std::strong_ordering operator<=>(const DenseVector& other) const noexcept;

  private:
    std::shared_ptr<const std::vector<double>> elements_;
};

/** Serializes an embedding as a bracketed numeric array. */
[[nodiscard]] std::string format_vector(const DenseVector& vector);

/** Constrains typed access to the exact types held by column buffers. */
template <typename T>
concept ColumnValue =
    std::same_as<T, std::int64_t> || std::same_as<T, double> || std::same_as<T, Boolean> ||
    std::same_as<T, std::string> || std::same_as<T, DenseVector>;

/** Maps a concrete C++ column element to its Stratum type. */
template <ColumnValue T> [[nodiscard]] constexpr DataType data_type_of() noexcept {
    if constexpr (std::same_as<T, std::int64_t>) {
        return DataType::int64;
    } else if constexpr (std::same_as<T, double>) {
        return DataType::double_precision;
    } else if constexpr (std::same_as<T, Boolean>) {
        return DataType::boolean;
    } else if constexpr (std::same_as<T, std::string>) {
        return DataType::string;
    } else {
        return DataType::vector;
    }
}

/** An owned scalar, with std::monostate representing SQL NULL. */
using Value = std::variant<std::monostate, std::int64_t, double, Boolean, std::string, DenseVector>;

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
