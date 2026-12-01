#include "io/numeric.hpp"

#include <charconv>
#include <cmath>
#include <locale>
#include <sstream>

namespace stratum::detail {

std::errc decimal_integer(std::string_view text, std::int64_t& value) {
    if (text.empty()) {
        return std::errc::invalid_argument;
    }
    if (text.starts_with('+') && text.size() > 1 && text[1] >= '0' && text[1] <= '9') {
        text.remove_prefix(1);
    }
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto result = std::from_chars(begin, end, value);
    return result.ptr == end ? result.ec : std::errc::invalid_argument;
}

std::optional<double> decimal_double(const std::string& text) {
    if (text.find_first_not_of("0123456789.+-eE") != std::string::npos) {
        return std::nullopt;
    }
    // Floating-point from_chars is unavailable on some Apple deployment targets.
    std::istringstream input(text);
    input.imbue(std::locale::classic());
    double value{};
    input >> std::noskipws >> value;
    // libc++ can signal range failure while returning a valid subnormal value.
    const bool conversion_failed = input.fail() && std::fpclassify(value) != FP_SUBNORMAL;
    if (input.bad() || conversion_failed || !input.eof() || !std::isfinite(value)) {
        return std::nullopt;
    }
    if (value == 0.0) {
        const auto mantissa = std::string_view(text).substr(0, text.find_first_of("eE"));
        if (mantissa.find_first_of("123456789") != std::string_view::npos) {
            return std::nullopt;
        }
    }
    return value;
}

} // namespace stratum::detail
