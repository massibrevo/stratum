#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "cli.hpp"
#include "stratum/engine.hpp"

namespace stratum::cli {

constexpr std::size_t default_limit = 10;

constexpr std::string_view usage = R"(Usage:
  stratum --version
  stratum sql [--db PATH] [--json | --csv] [--script] [--max-rows N] [--max-scan-rows N] [--max-memory-bytes N] [--max-temp-bytes N] [--temp-dir PATH] [--threads N] [STATEMENT]
  stratum import TABLE FILE [--db PATH] [--schema NAME:TYPE,... | --text] [--replace | --append]
  stratum backup DESTINATION [--db PATH]
  stratum verify [--db PATH]
  stratum migrate TABLE [--db PATH]
  stratum inspect FILE [--schema NAME:TYPE,...]
  stratum preview FILE [--schema NAME:TYPE,...] [--limit N]

SQL reads stdin when STATEMENT is omitted. Database path defaults to ./stratum-data.
Import infers types unless --schema or --text is specified.
CSV inspect and preview default to text columns. Preview displays up to 10 rows.
)";

struct Options {
    std::optional<stratum::Schema> schema;
    std::size_t limit = default_limit;
};

void write_text(std::ostream& output, std::string_view text) {
    constexpr std::string_view hex = "0123456789abcdef";
    for (const char byte : text) {
        switch (byte) {
        case '\\':
            output << "\\\\";
            break;
        case '\t':
            output << "\\t";
            break;
        case '\n':
            output << "\\n";
            break;
        case '\r':
            output << "\\r";
            break;
        default: {
            const auto code = static_cast<unsigned char>(byte);
            if (code < 0x20 || code == 0x7f) {
                output << "\\x" << hex[code / 16] << hex[code % 16];
            } else {
                output.put(byte);
            }
            break;
        }
        }
    }
}

stratum::DataType parse_type(std::string_view name) {
    using stratum::DataType;
    constexpr std::array supported{DataType::int64, DataType::double_precision, DataType::boolean,
                                   DataType::string, DataType::vector};
    for (const auto type : supported) {
        if (stratum::type_name(type) == name) {
            return type;
        }
    }
    throw std::invalid_argument("unknown schema type '" + std::string(name) + "'");
}

stratum::Schema parse_schema(std::string_view text) {
    std::vector<stratum::ColumnDefinition> columns;
    while (true) {
        const auto comma = text.find(',');
        const auto entry = text.substr(0, comma);
        const auto colon = entry.find(':');
        if (colon == std::string_view::npos || colon == 0 || colon == entry.size() - 1) {
            throw std::invalid_argument("--schema expects comma-separated NAME:TYPE pairs");
        }
        auto spelling = entry.substr(colon + 1);
        std::size_t dimensions = 0;
        if (spelling.starts_with("vector(") && spelling.ends_with(')')) {
            dimensions = parse_limit(spelling.substr(7, spelling.size() - 8), "vector dimensions");
            if (dimensions == 0 || dimensions > max_vector_dimensions)
                throw std::invalid_argument("vector dimensions must be between 1 and 16384");
            spelling = "vector";
        }
        columns.push_back(
            {std::string(entry.substr(0, colon)), parse_type(spelling), true, dimensions});
        if (comma == std::string_view::npos) {
            break;
        }
        text.remove_prefix(comma + 1);
    }
    try {
        return stratum::Schema(std::move(columns));
    } catch (const stratum::Error& error) {
        throw std::invalid_argument(error.what());
    }
}

std::size_t parse_limit(std::string_view text, std::string_view option) {
    std::size_t limit{};
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto result = std::from_chars(begin, end, limit);
    if (result.ec != std::errc{} || result.ptr != end) {
        throw std::invalid_argument(std::string(option) +
                                    " expects a nonnegative integer in range");
    }
    return limit;
}

Options parse_options(std::span<char*> args, bool is_preview) {
    Options options;
    bool limit_given = false;
    for (std::size_t index = 0; index < args.size(); ++index) {
        const std::string_view flag(args[index]);
        if (flag == "--schema" && !options.schema && index + 1 < args.size()) {
            options.schema = parse_schema(args[++index]);
        } else if (flag == "--limit" && is_preview && !limit_given && index + 1 < args.size()) {
            options.limit = parse_limit(args[++index]);
            limit_given = true;
        } else {
            throw std::invalid_argument("unexpected, repeated, or incomplete option '" +
                                        std::string(flag) + "'");
        }
    }
    return options;
}

void inspect(const stratum::Table& table) {
    std::cout << "Rows: " << table.row_count() << '\n';
    std::cout << "Columns: " << table.schema().size() << '\n';
    for (const auto& definition : table.schema().columns()) {
        write_text(std::cout, definition.name);
        std::cout << '\t' << stratum::type_name(definition.type) << '\n';
    }
}

void write_cell(const stratum::Column& column, std::size_t row) {
    using stratum::DataType;
    switch (column.type()) {
    case DataType::int64:
        std::cout << column.at<std::int64_t>(row);
        break;
    case DataType::double_precision:
        std::cout << column.at<double>(row);
        break;
    case DataType::boolean:
        std::cout << (column.at<stratum::Boolean>(row) == stratum::Boolean::true_value ? "true"
                                                                                       : "false");
        break;
    case DataType::string:
        write_text(std::cout, column.at<std::string>(row));
        break;
    case DataType::vector:
        std::cout << format_vector(column.at<DenseVector>(row));
        break;
    }
}

void preview(const stratum::Table& table, std::size_t limit) {
    const auto definitions = table.schema().columns();
    for (std::size_t index = 0; index < definitions.size(); ++index) {
        if (index != 0) {
            std::cout << '\t';
        }
        write_text(std::cout, definitions[index].name);
    }
    std::cout << '\n' << std::setprecision(std::numeric_limits<double>::max_digits10);
    const auto rows = std::min(limit, table.row_count());
    for (std::size_t row = 0; row < rows; ++row) {
        for (std::size_t column = 0; column < definitions.size(); ++column) {
            if (column != 0) {
                std::cout << '\t';
            }
            write_cell(table.column(column), row);
        }
        std::cout << '\n';
    }
}

} // namespace stratum::cli

int main(int argc, char* argv[]) {
    using namespace stratum::cli;
    const auto args = std::span(argv, static_cast<std::size_t>(argc));
    std::cout.imbue(std::locale::classic());
    if (args.size() <= 1 || (args.size() == 2 && std::string_view(args[1]) == "--help")) {
        std::cout << usage;
        return 0;
    }
    const std::string_view command(args[1]);
    if (args.size() == 2 && command == "--version") {
        std::cout << "stratum " << stratum::version() << '\n';
        return 0;
    }
    const bool is_preview = command == "preview";
    const bool database_command = command == "sql" || command == "import" || command == "backup" ||
                                  command == "verify" || command == "migrate";
    if (!database_command && (args.size() < 3 || (!is_preview && command != "inspect"))) {
        std::cerr << usage;
        return 2;
    }

    try {
        if (database_command) {
            run_database(command, args.subspan(2));
            return std::cout ? 0 : 1;
        }
        const auto options = parse_options(args.subspan(3), is_preview);
        const stratum::Engine engine;
        const auto table =
            options.schema ? engine.load_csv(args[2], *options.schema) : engine.load_csv(args[2]);
        if (is_preview) {
            preview(table, options.limit);
        } else {
            inspect(table);
        }
    } catch (const std::invalid_argument& error) {
        std::cerr << "stratum: ";
        write_text(std::cerr, error.what());
        std::cerr << '\n';
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "stratum: ";
        write_text(std::cerr, error.what());
        std::cerr << '\n';
        return 1;
    }
    return std::cout ? 0 : 1;
}
