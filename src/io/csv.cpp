#include "io/csv.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <locale>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>

#include "stratum/error.hpp"

namespace stratum::detail {
namespace {

enum class FieldState : std::uint8_t { start, unquoted, quoted, after_quote };

std::string location(std::size_t record, std::size_t field) {
    return "record " + std::to_string(record) + ", field " + std::to_string(field) + ": ";
}

Schema header_schema(std::vector<std::string>& fields) {
    if (fields.front().starts_with("\xef\xbb\xbf")) {
        throw Error(ErrorCode::invalid_csv, "record 1: remove the UTF-8 byte order mark");
    }
    std::vector<ColumnDefinition> definitions;
    definitions.reserve(fields.size());
    for (auto& field : fields) {
        definitions.push_back({std::move(field), DataType::string});
    }
    try {
        return Schema(std::move(definitions));
    } catch (const Error& error) {
        throw Error(ErrorCode::invalid_csv, std::string("record 1: ") + error.what());
    }
}

void check_header(const Schema& actual, const Schema& expected) {
    if (actual.size() != expected.size()) {
        throw Error(ErrorCode::schema_mismatch,
                    "record 1: expected " + std::to_string(expected.size()) +
                        " columns in the header, found " + std::to_string(actual.size()));
    }
    const auto actual_columns = actual.columns();
    const auto expected_columns = expected.columns();
    for (std::size_t index = 0; index < actual.size(); ++index) {
        if (actual_columns[index].name != expected_columns[index].name) {
            throw Error(ErrorCode::schema_mismatch, location(1, index + 1) + "expected column '" +
                                                        expected_columns[index].name +
                                                        "', found '" + actual_columns[index].name +
                                                        "'");
        }
    }
}

Column::Storage empty_buffer(DataType type) {
    switch (type) {
    case DataType::int64:
        return std::vector<std::int64_t>{};
    case DataType::double_precision:
        return std::vector<double>{};
    case DataType::boolean:
        return std::vector<Boolean>{};
    case DataType::string:
        return std::vector<std::string>{};
    }
    throw Error(ErrorCode::invalid_schema, "unknown CSV column type");
}

[[noreturn]] void invalid_value(std::size_t record, std::size_t field,
                                const ColumnDefinition& column, const char* reason) {
    throw Error(ErrorCode::invalid_value,
                location(record, field) + "column '" + column.name + "': " + reason);
}

std::int64_t parse_int64(std::string_view text, std::size_t record, std::size_t field,
                         const ColumnDefinition& column) {
    if (text.starts_with('+') && text.size() > 1 && text[1] >= '0' && text[1] <= '9') {
        text.remove_prefix(1);
    }
    std::int64_t value{};
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto result = std::from_chars(begin, end, value);
    if (result.ec == std::errc::result_out_of_range) {
        invalid_value(record, field, column, "integer is outside the int64 range");
    }
    if (result.ec != std::errc{} || result.ptr != end) {
        invalid_value(record, field, column, "expected a base-10 int64");
    }
    return value;
}

double parse_double(const std::string& text, std::size_t record, std::size_t field,
                    const ColumnDefinition& column) {
    constexpr auto* expected = "expected a finite decimal double in range";
    if (text.find_first_not_of("0123456789.+-eE") != std::string::npos) {
        invalid_value(record, field, column, expected);
    }

    // Floating-point from_chars is unavailable on some Apple deployment targets.
    std::istringstream input(text);
    input.imbue(std::locale::classic());
    double value{};
    input >> std::noskipws >> value;
    // libc++ can signal range failure while returning a valid subnormal value.
    const bool conversion_failed = input.fail() && std::fpclassify(value) != FP_SUBNORMAL;
    if (input.bad() || conversion_failed || !input.eof() || !std::isfinite(value)) {
        invalid_value(record, field, column, expected);
    }
    if (value == 0.0) {
        const auto mantissa = std::string_view(text).substr(0, text.find_first_of("eE"));
        if (mantissa.find_first_of("123456789") != std::string_view::npos) {
            invalid_value(record, field, column, "double underflowed to zero");
        }
    }
    return value;
}

Boolean parse_boolean(std::string_view text, std::size_t record, std::size_t field,
                      const ColumnDefinition& column) {
    if (text == "true" || text == "1") {
        return Boolean::true_value;
    }
    if (text == "false" || text == "0") {
        return Boolean::false_value;
    }
    invalid_value(record, field, column, "expected true, false, 1, or 0");
}

void append_value(Column::Storage& buffer, std::string& text, std::size_t record, std::size_t field,
                  const ColumnDefinition& column) {
    std::visit(
        [&]<typename T>(std::vector<T>& values) {
            if constexpr (std::same_as<T, std::string>) {
                values.push_back(std::move(text));
            } else if constexpr (std::same_as<T, std::int64_t>) {
                values.push_back(parse_int64(text, record, field, column));
            } else if constexpr (std::same_as<T, double>) {
                values.push_back(parse_double(text, record, field, column));
            } else {
                values.push_back(parse_boolean(text, record, field, column));
            }
        },
        buffer);
}

} // namespace

int CsvRecords::read_byte() {
    const int byte = input_.get();
    if (input_.bad() || (input_.fail() && !input_.eof())) {
        throw Error(ErrorCode::file_read,
                    "could not read CSV record " + std::to_string(record_number_ + 1));
    }
    return byte;
}

void CsvRecords::malformed(std::size_t field, const char* message) const {
    throw Error(ErrorCode::invalid_csv, location(record_number_ + 1, field) + message);
}

bool CsvRecords::next(std::vector<std::string>& fields) {
    fields.clear();
    std::string field;
    auto state = FieldState::start;
    using Traits = std::char_traits<char>;

    while (true) {
        const int next_byte = read_byte();
        if (Traits::eq_int_type(next_byte, Traits::eof())) {
            if (state == FieldState::quoted) {
                malformed(fields.size() + 1, "unterminated quoted field");
            }
            if (state == FieldState::start && fields.empty()) {
                return false;
            }
            break;
        }

        const char byte = Traits::to_char_type(next_byte);
        if (state == FieldState::quoted) {
            if (byte == '"') {
                state = FieldState::after_quote;
            } else {
                field.push_back(byte);
            }
            continue;
        }

        if (byte == ',') {
            fields.push_back(std::move(field));
            field.clear();
            state = FieldState::start;
            continue;
        }
        if (byte == '\n' || byte == '\r') {
            if (byte == '\r' && read_byte() != '\n') {
                malformed(fields.size() + 1,
                          "a carriage return outside quotes must be followed by LF");
            }
            break;
        }
        if (byte == '"') {
            if (state == FieldState::unquoted) {
                malformed(fields.size() + 1, "unexpected quote inside an unquoted field");
            }
            if (state == FieldState::after_quote) {
                field.push_back('"');
            }
            state = FieldState::quoted;
            continue;
        }
        if (state == FieldState::after_quote) {
            malformed(fields.size() + 1, "expected a comma or end of record after a closing quote");
        }
        field.push_back(byte);
        state = FieldState::unquoted;
    }

    fields.push_back(std::move(field));
    ++record_number_;
    return true;
}

Table read_csv(std::istream& input, const Schema* explicit_schema) {
    CsvRecords records(input);
    std::vector<std::string> fields;
    if (!records.next(fields)) {
        throw Error(ErrorCode::invalid_csv, "record 1: CSV is missing a header");
    }

    auto schema = header_schema(fields);
    if (explicit_schema != nullptr) {
        check_header(schema, *explicit_schema);
        schema = *explicit_schema;
    }
    const auto definitions = schema.columns();
    std::vector<Column::Storage> buffers;
    buffers.reserve(schema.size());
    for (const auto& definition : definitions) {
        buffers.push_back(empty_buffer(definition.type));
    }

    while (records.next(fields)) {
        const auto record = records.record_number();
        if (fields.size() != buffers.size()) {
            throw Error(ErrorCode::invalid_csv, "record " + std::to_string(record) + ": expected " +
                                                    std::to_string(buffers.size()) +
                                                    " fields, found " +
                                                    std::to_string(fields.size()));
        }
        for (std::size_t index = 0; index < buffers.size(); ++index) {
            append_value(buffers[index], fields[index], record, index + 1, definitions[index]);
        }
    }

    std::vector<Column> columns;
    columns.reserve(buffers.size());
    for (auto& buffer : buffers) {
        columns.emplace_back(std::move(buffer));
    }
    return Table(std::move(schema), std::move(columns));
}

} // namespace stratum::detail
