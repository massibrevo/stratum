#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace stratum::detail {

[[nodiscard]] std::errc decimal_integer(std::string_view text, std::int64_t& value);
[[nodiscard]] std::optional<double> decimal_double(const std::string& text);

} // namespace stratum::detail
