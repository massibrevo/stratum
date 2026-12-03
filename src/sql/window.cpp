#include "sql/window.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <utility>

namespace stratum::detail {
namespace {

using enum Operation;

struct IntegerSum {
    // Two unsigned words hold the exact signed total of any INT64-sized window.
    std::uint64_t low = 0;
    std::uint64_t high = 0;

    void add(IntegerSum right) {
        low += right.low;
        high += right.high + static_cast<std::uint64_t>(low < right.low);
    }

    [[nodiscard]] std::int64_t result() const {
        const auto value = std::bit_cast<std::int64_t>(low);
        const auto sign = value < 0 ? std::numeric_limits<std::uint64_t>::max() : 0;
        if (high != sign)
            throw Error(ErrorCode::arithmetic, "INT64 window sum overflow");
        return value;
    }
};

struct Summary {
    std::size_t seen = 0;
    IntegerSum integer;
    long double real = 0;
    const Value* extremum = nullptr;
};

class FrameAggregates {
  public:
    FrameAggregates(const Window& window, std::span<const WindowEntry> entries,
                    QueryResources& resources)
        : operation_(window.aggregate), size_(entries.size()),
          integer_(operation_ == sum && window.type != DataType::double_precision), memory_(resources) {
        if (operation_ == count && !window.input && !window.filter)
            return; // COUNT(*) can use the frame length alone.
        if (size_ > std::numeric_limits<std::size_t>::max() / (2 * sizeof(Summary)))
            throw Error(ErrorCode::resource_limit, "window aggregate is too large");
        memory_.add(2 * size_ * sizeof(Summary));
        tree_.resize(2 * size_);
        for (std::size_t index = 0; index < size_; ++index) {
            if (!entries[index].eligible)
                continue;
            const auto& input = entries[index].input;
            if (window.input && stratum::is_null(input))
                continue;
            auto& leaf = tree_[size_ + index];
            leaf.seen = 1;
            if (operation_ == min || operation_ == max) {
                leaf.extremum = &input;
            } else if (integer_) {
                const auto number = std::get<std::int64_t>(input);
                leaf.integer = {static_cast<std::uint64_t>(number),
                                number < 0 ? std::numeric_limits<std::uint64_t>::max() : 0};
            } else if (operation_ == sum || operation_ == avg) {
                if (const auto* number = std::get_if<double>(&input))
                    leaf.real = *number;
                else
                    leaf.real = static_cast<long double>(std::get<std::int64_t>(input));
            }
        }
        for (auto index = size_; index > 1;) {
            --index;
            tree_[index] = combine(tree_[index * 2], tree_[index * 2 + 1]);
        }
    }

    [[nodiscard]] Value evaluate(std::size_t first, std::size_t last) const {
        if (tree_.empty())
            return static_cast<std::int64_t>(last - first);
        Summary left;
        Summary right;
        for (first += size_, last += size_; first < last; first /= 2, last /= 2) {
            if (first % 2 != 0)
                left = combine(left, tree_[first++]);
            if (last % 2 != 0)
                right = combine(tree_[--last], right);
        }
        const auto result = combine(left, right);
        if (operation_ == count)
            return static_cast<std::int64_t>(result.seen);
        if (result.seen == 0)
            return {};
        if (result.extremum)
            return *result.extremum;
        if (integer_)
            return result.integer.result();
        const auto number = static_cast<double>(result.real);
        if (!std::isfinite(number))
            throw Error(ErrorCode::arithmetic, "floating-point window aggregate is out of range");
        return number;
    }

  private:
    [[nodiscard]] Summary combine(Summary left, const Summary& right) const {
        if (left.seen == 0 || right.seen == 0)
            return left.seen != 0 ? left : right;
        left.seen += right.seen;
        if (integer_) {
            left.integer.add(right.integer);
        } else if (operation_ == avg) {
            const auto weight = static_cast<long double>(right.seen) /
                                static_cast<long double>(left.seen);
            left.real = std::lerp(left.real, right.real, weight);
        } else if (operation_ == sum) {
            left.real += right.real;
        } else if (left.extremum) {
            const auto order = compare(*right.extremum, *left.extremum);
            if (operation_ == min ? order < 0 : order > 0)
                left.extremum = right.extremum;
        }
        return left;
    }

    Operation operation_;
    std::size_t size_;
    bool integer_;
    MemoryCharge memory_;
    std::vector<Summary> tree_;
};

std::size_t boundary(FrameBound bound, std::size_t position, std::size_t size, bool end) {
    using enum FrameBoundary;
    switch (bound.kind) {
    case unbounded_preceding:
        return 0;
    case preceding:
        return bound.offset > position ? 0 : position - bound.offset + end;
    case current:
        return position + end;
    case following:
        return bound.offset >= size - position ? size : position + bound.offset + end;
    case unbounded_following:
        return size;
    }
    return 0;
}

} // namespace

void evaluate_partition(const Window& window, std::span<WindowEntry> entries,
                        QueryResources& resources,
                        const std::function<void(std::size_t, Value)>& emit) {
    using enum WindowFunction;
    const auto size = entries.size();
    if (size > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw Error(ErrorCode::arithmetic, "window partition exceeds INT64 range");
    if (!window.ordering.empty()) {
        std::ranges::sort(entries, [&](const auto& a, const auto& b) {
            for (std::size_t index = 0; index < window.ordering.size(); ++index) {
                const auto& direction = window.ordering[index];
                const auto order = compare_order(a.order[index], b.order[index],
                                                 direction.descending, direction.nulls_first);
                if (order != 0)
                    return order < 0;
            }
            return a.row < b.row;
        });
    }
    if (window.function == row_number || window.function == rank || window.function == dense_rank) {
        std::int64_t current_rank = 0;
        std::int64_t dense = 0;
        for (std::size_t index = 0; index < size; ++index) {
            const auto position = static_cast<std::int64_t>(index) + 1;
            if (index == 0 || !KeyEqual{}(entries[index - 1].order, entries[index].order)) {
                current_rank = position;
                ++dense;
            }
            emit(entries[index].row, window.function == row_number ? position
                                       : window.function == rank   ? current_rank
                                                                  : dense);
        }
        return;
    }

    std::optional<FrameAggregates> aggregates;
    if (window.function == aggregate)
        aggregates.emplace(window, entries, resources);
    MemoryCharge peer_memory(resources);
    std::vector<std::size_t> groups;
    if (window.frame.unit != FrameUnit::rows) {
        peer_memory.add(2 * sizeof(std::size_t));
        groups.push_back(0);
        for (std::size_t index = 1; index < size; ++index) {
            if (!KeyEqual{}(entries[index - 1].order, entries[index].order)) {
                peer_memory.add(2 * sizeof(std::size_t));
                groups.push_back(index);
            }
        }
        peer_memory.add(2 * sizeof(std::size_t));
        groups.push_back(size);
    }
    std::size_t peer = 0;
    std::size_t previous_first = missing_row;
    std::size_t previous_last = size;
    Value value;
    for (std::size_t index = 0; index < size; ++index) {
        std::size_t first;
        std::size_t last;
        if (groups.empty()) {
            first = boundary(window.frame.first, index, size, false);
            last = boundary(window.frame.last, index, size, true);
        } else {
            if (index == groups[peer + 1])
                ++peer;
            first = groups[boundary(window.frame.first, peer, groups.size() - 1, false)];
            last = groups[boundary(window.frame.last, peer, groups.size() - 1, true)];
        }
        if (first != previous_first || last != previous_last) {
            if (first >= last) {
                value = window.aggregate == count ? Value{std::int64_t{0}} : Value{};
            } else if (aggregates) {
                value = aggregates->evaluate(first, last);
            } else {
                value = entries[window.function == first_value ? first : last - 1].input;
            }
            previous_first = first;
            previous_last = last;
        }
        emit(entries[index].row, value);
    }
}

} // namespace stratum::detail
