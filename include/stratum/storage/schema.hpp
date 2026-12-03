#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "stratum/types.hpp"

namespace stratum {

/** Metadata for one column in schema order. */
struct ColumnDefinition {
    std::string name;           ///< Case-sensitive column name.
    DataType type;              ///< Type required of the corresponding buffer.
    bool nullable = true;       ///< Whether SQL NULL is allowed.
    std::size_t dimensions = 0; ///< Fixed vector width, or zero for variable width.
};

/** Ordered column definitions with nonempty, unique, case-sensitive names. */
class Schema {
  public:
    /** Validates and takes ownership of the ordered definitions. */
    explicit Schema(std::vector<ColumnDefinition> columns);
    /** Copies the definitions into independent storage. */
    Schema(const Schema&) = default;
    /** Transfers ownership of the definitions. */
    Schema(Schema&&) noexcept = default;
    /** Replaces the definitions and invalidates borrowed views. */
    Schema& operator=(Schema other) noexcept;

    /** Returns the column count. */
    [[nodiscard]] std::size_t size() const noexcept { return columns_.size(); }

    /** Finds the zero-based index of an exact name, or returns an empty result. */
    [[nodiscard]] std::optional<std::size_t> find(std::string_view name) const noexcept;

    /** Borrows definitions in order until the schema is moved, replaced, or destroyed. */
    [[nodiscard]] std::span<const ColumnDefinition> columns() const& noexcept { return columns_; }
    std::span<const ColumnDefinition> columns() const&& = delete;

  private:
    std::vector<ColumnDefinition> columns_;
};

} // namespace stratum
