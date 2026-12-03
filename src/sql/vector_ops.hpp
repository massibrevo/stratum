#pragma once

#include <span>

#include "sql/ast.hpp"

namespace stratum::detail {

[[nodiscard]] Value vector_operation(Operation operation, const DenseVector& first,
                                     const DenseVector& second = {});

} // namespace stratum::detail
