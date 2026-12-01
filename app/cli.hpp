#pragma once

#include <cstddef>
#include <iosfwd>
#include <span>
#include <string_view>

#include "stratum/storage/schema.hpp"

namespace stratum::cli {

void write_text(std::ostream& output, std::string_view text);
[[nodiscard]] Schema parse_schema(std::string_view text);
[[nodiscard]] std::size_t parse_limit(std::string_view text, std::string_view option = "--limit");
void run_database(std::string_view command, std::span<char*> arguments);

} // namespace stratum::cli
