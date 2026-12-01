#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "stratum/types.hpp"

namespace stratum {

struct ColumnDefinition {
    std::string name;
    DataType type;
};

/** Ordered column definitions with nonempty, unique, case-sensitive names. */
class Schema {
  public:
    explicit Schema(std::vector<ColumnDefinition> columns);
    Schema(const Schema&) = default;
    Schema(Schema&&) noexcept = default;
    Schema& operator=(Schema other) noexcept;

    [[nodiscard]] std::size_t size() const noexcept { return columns_.size(); }
    [[nodiscard]] std::optional<std::size_t> find(std::string_view name) const noexcept;
    [[nodiscard]] std::span<const ColumnDefinition> columns() const& noexcept { return columns_; }
    std::span<const ColumnDefinition> columns() const&& = delete;

  private:
    std::vector<ColumnDefinition> columns_;
};

} // namespace stratum
