#include "sql/vector_ops.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "stratum/error.hpp"

namespace stratum::detail {
namespace {

double magnitude(std::span<const double> values) {
    double largest = 0;
    for (const auto value : values)
        largest = std::max(largest, std::abs(value));
    return largest;
}

double finite_result(long double value) {
    const auto answer = static_cast<double>(value);
    if (!std::isfinite(answer))
        throw Error(ErrorCode::arithmetic,
                    "vector operation produced a result outside DOUBLE range");
    return answer;
}

} // namespace

Value vector_operation(Operation operation, const DenseVector& first, const DenseVector& second) {
    using enum Operation;
    const auto a = first.elements();
    const auto b = second.elements();
    if (operation == vector_dims)
        return static_cast<std::int64_t>(a.size());
    if (operation == vector_normalize) {
        const auto scale = magnitude(a);
        if (scale == 0)
            return {};
        long double square = 0;
        for (const auto value : a) {
            const auto part = static_cast<long double>(value) / scale;
            square += part * part;
        }
        const auto norm = std::sqrt(square);
        std::vector<double> normalized;
        normalized.reserve(a.size());
        for (const auto value : a)
            normalized.push_back(
                static_cast<double>((static_cast<long double>(value) / scale) / norm));
        return DenseVector(std::move(normalized));
    }
    if (a.size() != b.size())
        throw Error(ErrorCode::invalid_value, "vector arguments must have the same dimensions");
    if (operation == vector_l2) {
        long double scale = 0;
        long double sum = 0;
        for (std::size_t index = 0; index < a.size(); ++index) {
            const auto delta = std::abs(static_cast<long double>(a[index]) - b[index]);
            if (delta == 0)
                continue;
            if (delta > scale) {
                const auto ratio = scale / delta;
                sum = 1 + sum * ratio * ratio;
                scale = delta;
            } else {
                const auto ratio = delta / scale;
                sum += ratio * ratio;
            }
        }
        return finite_result(scale * std::sqrt(sum));
    }
    if (operation == vector_dot || operation == vector_negative_dot) {
        long double dot = 0;
        for (std::size_t index = 0; index < a.size(); ++index)
            dot += static_cast<long double>(a[index]) * b[index];
        return finite_result(operation == vector_dot ? dot : -dot);
    }

    const auto scale_a = magnitude(a);
    const auto scale_b = magnitude(b);
    if (scale_a == 0 || scale_b == 0)
        return {};
    long double dot = 0;
    long double norm_a = 0;
    long double norm_b = 0;
    for (std::size_t index = 0; index < a.size(); ++index) {
        const auto x = static_cast<long double>(a[index]) / scale_a;
        const auto y = static_cast<long double>(b[index]) / scale_b;
        dot += x * y;
        norm_a += x * x;
        norm_b += y * y;
    }
    const auto cosine = std::clamp(dot / std::sqrt(norm_a * norm_b), -1.0L, 1.0L);
    return static_cast<double>(operation == vector_cosine_distance ? 1 - cosine : cosine);
}

} // namespace stratum::detail
