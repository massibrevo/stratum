#pragma once

#include <optional>
#include <string_view>

#include "stratum/types.hpp"

namespace stratum::detail {

[[nodiscard]] std::optional<DenseVector> parse_vector_text(std::string_view text);

} // namespace stratum::detail
