#include "stratum/types.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <utility>

#include "stratum/error.hpp"

namespace stratum {

DenseVector::DenseVector(std::vector<double> elements) {
    if (elements.empty() || elements.size() > max_vector_dimensions) {
        throw Error(ErrorCode::invalid_value, "a vector must contain 1 to 16384 elements");
    }
    if (!std::ranges::all_of(elements, [](double element) { return std::isfinite(element); })) {
        throw Error(ErrorCode::invalid_value, "vector elements must be finite");
    }
    elements_ = std::make_shared<const std::vector<double>>(std::move(elements));
}

std::span<const double> DenseVector::elements() const noexcept {
    return elements_ ? std::span<const double>(*elements_) : std::span<const double>{};
}

bool DenseVector::operator==(const DenseVector& other) const noexcept {
    return elements_ == other.elements_ || std::ranges::equal(elements(), other.elements());
}

std::strong_ordering DenseVector::operator<=>(const DenseVector& other) const noexcept {
    const auto left = elements();
    const auto right = other.elements();
    const auto number_order = [](double a, double b) {
        if (a < b)
            return std::strong_ordering::less;
        if (a > b)
            return std::strong_ordering::greater;
        return std::strong_ordering::equal;
    };
    return std::lexicographical_compare_three_way(left.begin(), left.end(), right.begin(),
                                                  right.end(), number_order);
}

std::string format_vector(const DenseVector& vector) {
    std::ostringstream result;
    result.imbue(std::locale::classic());
    result << std::setprecision(std::numeric_limits<double>::max_digits10) << '[';
    bool separator = false;
    for (const double element : vector.elements()) {
        if (separator)
            result << ',';
        result << element;
        separator = true;
    }
    result << ']';
    return std::move(result).str();
}

} // namespace stratum
