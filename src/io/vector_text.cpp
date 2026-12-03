#include "io/vector_text.hpp"

#include <utility>

#include "io/numeric.hpp"

namespace stratum::detail {
namespace {

std::string_view trim(std::string_view input) {
    constexpr std::string_view whitespace = " \t\r\n";
    const auto begin = input.find_first_not_of(whitespace);
    if (begin == std::string_view::npos)
        return {};
    return input.substr(begin, input.find_last_not_of(whitespace) - begin + 1);
}

} // namespace

std::optional<DenseVector> parse_vector_text(std::string_view text) {
    text = trim(text);
    if (text.size() < 3 || text.front() != '[' || text.back() != ']')
        return std::nullopt;
    text.remove_prefix(1);
    text.remove_suffix(1);
    std::vector<double> values;
    for (;;) {
        const auto comma = text.find(',');
        const auto number = decimal_double(std::string(trim(text.substr(0, comma))));
        if (!number || values.size() == max_vector_dimensions)
            return std::nullopt;
        values.push_back(*number);
        if (comma == std::string_view::npos)
            return DenseVector(std::move(values));
        text.remove_prefix(comma + 1);
    }
}

} // namespace stratum::detail
