#pragma once

#include "sql/expression.hpp"
#include "sql/spill.hpp"

namespace stratum::detail {

struct WindowEntry {
    std::size_t row;
    std::vector<Value> order;
    Value input;
    bool eligible;
};

void evaluate_partition(const Window& window, std::span<WindowEntry> entries,
                        QueryResources& resources,
                        const std::function<void(std::size_t, Value)>& emit);

} // namespace stratum::detail
