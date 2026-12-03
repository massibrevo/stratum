#include "cli.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>

#include "stratum/database.hpp"
#include "stratum/error.hpp"

namespace stratum::cli {
namespace {

constexpr auto sql_input_cap = 1024U * 1024U;

struct Arguments {
    std::string_view directory = "stratum-data";
    bool directory_set = false;
    bool json = false;
    bool csv = false;
    bool script = false;
    bool temp_set = false;
    bool threads_set = false;
    QueryOptions query;
    ImportOptions import;
    std::optional<std::string_view> statement;
};

std::string_view take_value(std::span<char*> args, std::size_t& index) {
    if (index + 1 == args.size()) {
        throw std::invalid_argument(std::string(args[index]) + " requires a value");
    }
    return args[++index];
}

Arguments parse(std::span<char*> args, bool is_import) {
    Arguments result;
    for (std::size_t index = 0; index < args.size(); ++index) {
        const std::string_view arg = args[index];
        if (arg == "--db" && !result.directory_set) {
            result.directory = take_value(args, index);
            result.directory_set = true;
        } else if (arg == "--json" && !result.json && !result.csv) {
            result.json = true;
        } else if (!is_import && arg == "--csv" && !result.csv && !result.json) {
            result.csv = true;
        } else if (!is_import && arg == "--script" && !result.script) {
            result.script = true;
        } else if (is_import && arg == "--schema" && !result.import.schema) {
            result.import.schema = parse_schema(take_value(args, index));
        } else if (is_import && arg == "--replace" && !result.import.replace) {
            result.import.replace = true;
        } else if (is_import && arg == "--append" && !result.import.append) {
            result.import.append = true;
        } else if (is_import && arg == "--text" && !result.import.all_text) {
            result.import.all_text = true;
        } else if (!is_import && arg == "--max-rows" && !result.query.max_rows) {
            result.query.max_rows = parse_limit(take_value(args, index), arg);
        } else if (!is_import && arg == "--max-scan-rows" && !result.query.max_scan_rows) {
            result.query.max_scan_rows = parse_limit(take_value(args, index), arg);
        } else if (!is_import && arg == "--max-memory-bytes" && !result.query.max_memory_bytes) {
            result.query.max_memory_bytes = parse_limit(take_value(args, index), arg);
        } else if (!is_import && arg == "--max-temp-bytes" && !result.temp_set) {
            result.query.max_temp_bytes = parse_limit(take_value(args, index), arg);
            result.temp_set = true;
        } else if (!is_import && arg == "--temp-dir" && result.query.temp_directory.empty()) {
            result.query.temp_directory = take_value(args, index);
            if (result.query.temp_directory.empty())
                throw std::invalid_argument("--temp-dir requires a nonempty directory");
        } else if (!is_import && arg == "--threads" && !result.threads_set) {
            result.query.threads = parse_limit(take_value(args, index), arg);
            result.threads_set = true;
        } else if (!is_import && !result.statement && (arg == "--" || !arg.starts_with("--"))) {
            result.statement = arg == "--" ? take_value(args, index) : arg;
        } else {
            throw std::invalid_argument("unexpected or repeated argument '" + std::string(arg) +
                                        "'");
        }
    }
    if (result.directory.empty()) {
        throw std::invalid_argument("--db requires a nonempty path or :memory:");
    }
    if (result.import.all_text && result.import.schema) {
        throw std::invalid_argument("--text and --schema cannot be combined");
    }
    if (result.import.append && (result.import.replace || result.import.all_text))
        throw std::invalid_argument("--append cannot be combined with --replace or --text");
    return result;
}

std::string read_sql() {
    std::string statement;
    std::array<char, 8192> buffer{};
    while (std::cin) {
        std::cin.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        statement.append(buffer.data(), static_cast<std::size_t>(std::cin.gcount()));
        if (statement.size() > sql_input_cap) {
            throw Error(ErrorCode::sql_syntax, "SQL input exceeds 1 MiB");
        }
    }
    if (std::cin.bad() || !std::cin.eof()) {
        throw Error(ErrorCode::file_read, "could not read SQL from stdin");
    }
    return statement;
}

// JSON clients expect UTF-8. Replace invalid input bytes in textual display only.
std::size_t utf8_width(std::string_view text, std::size_t i) {
    const auto byte = [&](std::size_t offset) { return static_cast<unsigned char>(text[offset]); };
    const auto first = byte(i);
    const auto width = first >= 0xC2 && first <= 0xDF   ? 2U
                       : first >= 0xE0 && first <= 0xEF ? 3U
                       : first >= 0xF0 && first <= 0xF4 ? 4U
                                                        : 0U;
    if (width == 0 || text.size() - i < width)
        return 0;
    for (std::size_t j = 1; j < width; ++j) {
        if ((byte(i + j) & 0xC0) != 0x80)
            return 0;
    }
    const auto second = byte(i + 1);
    if ((first == 0xE0 && second < 0xA0) || (first == 0xED && second >= 0xA0) ||
        (first == 0xF0 && second < 0x90) || (first == 0xF4 && second >= 0x90))
        return 0;
    return width;
}

void json_string(std::ostream& output, std::string_view text) {
    constexpr std::string_view hex = "0123456789abcdef";
    output << '"';
    for (std::size_t i = 0; i < text.size();) {
        const auto item = static_cast<unsigned char>(text[i]);
        if (item >= 0x80) {
            const auto width = utf8_width(text, i);
            if (width == 0) {
                output << "\\ufffd";
                ++i;
            } else {
                output << text.substr(i, width);
                i += width;
            }
            continue;
        }
        if (item == '"' || item == '\\')
            output << '\\' << text[i];
        else if (item < 0x20)
            output << "\\u00" << hex[item >> 4] << hex[item & 15];
        else
            output.put(text[i]);
        ++i;
    }
    output << '"';
}

void cell(std::ostream& output, const Value& value, bool json) {
    std::visit(
        [&]<typename T>(const T& data) {
            if constexpr (std::same_as<T, std::monostate>) {
                output << (json ? "null" : "NULL");
            } else if constexpr (std::same_as<T, Boolean>) {
                output << (data == Boolean::true_value ? "true" : "false");
            } else if constexpr (std::same_as<T, std::string>) {
                if (json)
                    json_string(output, data);
                else
                    write_text(output, data);
            } else if constexpr (std::same_as<T, DenseVector>) {
                output << format_vector(data);
            } else if constexpr (std::same_as<T, std::int64_t>) {
                if (json)
                    output << '"';
                output << data;
                if (json)
                    output << '"';
            } else {
                output << data;
            }
        },
        value);
}

void json_result(const QueryResult& result) {
    std::cout << "{\"columns\":[";
    for (std::size_t index = 0; index < result.columns.size(); ++index) {
        if (index != 0)
            std::cout << ',';
        const auto& column = result.columns[index];
        std::cout << "{\"name\":";
        json_string(std::cout, column.name);
        std::cout << ",\"type\":";
        if (column.type)
            json_string(std::cout, type_name(*column.type));
        else
            std::cout << "null";
        std::cout << '}';
    }
    std::cout << "],\"rows\":[";
    for (std::size_t row = 0; row < result.rows.size(); ++row) {
        if (row != 0)
            std::cout << ',';
        std::cout << '[';
        for (std::size_t col = 0; col < result.rows[row].size(); ++col) {
            if (col != 0)
                std::cout << ',';
            cell(std::cout, result.rows[row][col], true);
        }
        std::cout << ']';
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(result.metrics.elapsed).count();
    std::cout << "],\"affectedRows\":";
    if (result.affected_rows)
        std::cout << *result.affected_rows;
    else
        std::cout << "null";
    std::cout << ",\"truncated\":" << (result.truncated ? "true" : "false")
              << ",\"metrics\":{\"rowsScanned\":" << result.metrics.rows_scanned
              << ",\"storageBytesRead\":" << result.metrics.storage_bytes_read
              << ",\"blocksSkipped\":" << result.metrics.blocks_skipped
              << ",\"spillBytesWritten\":" << result.metrics.spill_bytes_written
              << ",\"scanWorkers\":" << result.metrics.scan_workers
              << ",\"vectorCandidates\":" << result.metrics.vector_candidates
              << ",\"vectorListsProbed\":" << result.metrics.vector_lists_probed
              << ",\"vectorIndexBytesRead\":" << result.metrics.vector_index_bytes
              << ",\"vectorTailRowsScanned\":" << result.metrics.vector_tail_rows_scanned
              << ",\"elapsedMs\":" << elapsed << "}}\n";
}

void text_result(const QueryResult& result) {
    if (result.affected_rows) {
        std::cout << *result.affected_rows << " rows affected\n";
        return;
    }
    for (std::size_t index = 0; index < result.columns.size(); ++index) {
        if (index != 0)
            std::cout << '\t';
        write_text(std::cout, result.columns[index].name);
    }
    std::cout << '\n';
    for (const auto& row : result.rows) {
        for (std::size_t index = 0; index < row.size(); ++index) {
            if (index != 0)
                std::cout << '\t';
            cell(std::cout, row[index], false);
        }
        std::cout << '\n';
    }
    if (result.truncated)
        std::cerr << "Result truncated by --max-rows\n";
}

void csv_text(std::string_view text) {
    std::cout << '"';
    for (const auto byte : text) {
        if (byte == '"')
            std::cout << '"';
        std::cout.put(byte);
    }
    std::cout << '"';
}

void csv_result(const QueryResult& result) {
    if (result.affected_rows) {
        std::cout << "affected_rows\n" << *result.affected_rows << '\n';
        return;
    }
    for (std::size_t index = 0; index < result.columns.size(); ++index) {
        if (index != 0)
            std::cout << ',';
        csv_text(result.columns[index].name);
    }
    std::cout << '\n';
    for (const auto& row : result.rows) {
        for (std::size_t index = 0; index < row.size(); ++index) {
            if (index != 0)
                std::cout << ',';
            const auto& value = row[index];
            if (const auto* text = std::get_if<std::string>(&value))
                csv_text(*text);
            else if (const auto* vector = std::get_if<DenseVector>(&value))
                csv_text(format_vector(*vector));
            else if (!is_null(value))
                cell(std::cout, value, false);
        }
        std::cout << '\n';
    }
    if (result.truncated)
        std::cerr << "Result truncated by --max-rows\n";
}

} // namespace

void run_database_admin(std::string_view command, std::span<char*> args) {
    const bool target_needed = command != "verify";
    const auto offset = static_cast<std::size_t>(target_needed);
    if ((args.size() != offset && args.size() != offset + 2) ||
        (args.size() > offset && std::string_view(args[offset]) != "--db"))
        throw std::invalid_argument("expected " + std::string(command) +
                                    (target_needed ? " TARGET" : "") + " [--db PATH]");
    const std::filesystem::path directory =
        args.size() > offset ? args[offset + 1] : "stratum-data";
    if (!std::filesystem::is_regular_file(directory / "stratum.meta"))
        throw Error(ErrorCode::database_io, "expected an existing Stratum database");
    Database database(directory);
    if (command == "verify") {
        database.verify();
        std::cout << "Database verified\n";
    } else if (command == "backup") {
        database.backup(args[0]);
        std::cout << "Backup verified and saved\n";
    } else {
        std::cout << (database.migrate(args[0]) ? "Table migrated\n"
                                                : "Table already uses blocks\n");
    }
}

void run_database(std::string_view command, std::span<char*> args) {
    if (command == "backup" || command == "verify" || command == "migrate") {
        run_database_admin(command, args);
        return;
    }
    const bool importing = command == "import";
    if (importing && args.size() < 2) {
        throw std::invalid_argument("import requires TABLE and FILE");
    }
    const auto options = parse(importing ? args.subspan(2) : args, importing);
    const auto statement = !importing && !options.statement ? read_sql() : std::string{};
    auto database = options.directory == ":memory:"
                        ? Database{}
                        : Database(std::filesystem::path(options.directory));
    std::cout << std::setprecision(std::numeric_limits<double>::max_digits10);
    if (importing) {
        const auto rows = database.import_csv(args[0], args[1], options.import);
        if (options.json) {
            std::cout << "{\"table\":";
            json_string(std::cout, args[0]);
            std::cout << ",\"rows\":" << rows << "}\n";
        } else {
            std::cout << "Imported " << rows << " rows into ";
            write_text(std::cout, args[0]);
            std::cout << '\n';
        }
    } else {
        const auto input = options.statement.value_or(statement);
        const auto result = options.script ? database.execute_script(input, options.query)
                                           : database.execute(input, options.query);
        if (options.json)
            json_result(result);
        else if (options.csv)
            csv_result(result);
        else
            text_result(result);
    }
}

} // namespace stratum::cli
