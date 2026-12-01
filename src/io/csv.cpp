#include "io/csv.hpp"

#include <cstdint>
#include <fstream>
#include <string_view>
#include <system_error>
#include <utility>

#include "io/numeric.hpp"
#include "storage/builder.hpp"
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

[[noreturn]] void invalid_value(std::size_t record, std::size_t field,
                                const ColumnDefinition& column, const char* reason) {
    throw Error(ErrorCode::invalid_value,
                location(record, field) + "column '" + column.name + "': " + reason);
}

std::int64_t parse_int64(std::string_view text, std::size_t record, std::size_t field,
                         const ColumnDefinition& column) {
    std::int64_t value{};
    const auto error = decimal_integer(text, value);
    if (error == std::errc::result_out_of_range) {
        invalid_value(record, field, column, "integer is outside the int64 range");
    }
    if (error != std::errc{}) {
        invalid_value(record, field, column, "expected a base-10 int64");
    }
    return value;
}

double parse_double(const std::string& text, std::size_t record, std::size_t field,
                    const ColumnDefinition& column) {
    const auto value = decimal_double(text);
    if (!value) {
        invalid_value(record, field, column, "expected a finite decimal double in range");
    }
    return *value;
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

DataType infer_type(const std::vector<std::string>& values) {
    bool boolean = true;
    bool numeric = true;
    bool decimal = false;
    bool has_value = false;
    bool large_integer = false;
    constexpr std::int64_t exact_integer_limit = 1LL << 53;
    for (const auto& text : values) {
        if (text.empty()) {
            continue;
        }
        has_value = true;
        boolean = boolean && (text == "true" || text == "false");
        if (numeric) {
            std::string_view digits(text);
            if (digits.starts_with('-') || digits.starts_with('+')) {
                digits.remove_prefix(1);
            }
            const bool padded =
                digits.size() > 1 && digits[0] == '0' && digits[1] >= '0' && digits[1] <= '9';
            std::int64_t value{};
            if (!padded && decimal_integer(text, value) == std::errc{}) {
                large_integer =
                    large_integer || value > exact_integer_limit || value < -exact_integer_limit;
            } else if (!padded && text.find_first_of(".eE") != std::string::npos &&
                       decimal_double(text)) {
                decimal = true;
            } else {
                numeric = false;
            }
        }
        if (!numeric && !boolean) {
            return DataType::string;
        }
    }
    if (!has_value) {
        return DataType::string;
    }
    if (boolean) {
        return DataType::boolean;
    }
    if (numeric && !(decimal && large_integer)) {
        return decimal ? DataType::double_precision : DataType::int64;
    }
    return DataType::string;
}

Table inferred_table(const Schema& schema, std::vector<Column::Storage> buffers) {
    std::vector<ColumnDefinition> definitions(schema.columns().begin(), schema.columns().end());
    std::vector<Column> columns;
    columns.reserve(buffers.size());
    for (std::size_t index = 0; index < buffers.size(); ++index) {
        auto& data = std::get<std::vector<std::string>>(buffers[index]);
        auto& definition = definitions[index];
        definition.type = infer_type(data);
        if (definition.type == DataType::string) {
            columns.emplace_back(std::move(buffers[index]));
            continue;
        }
        auto typed = empty_storage(definition.type);
        std::visit([&](auto& values) { values.reserve(data.size()); }, typed);
        std::vector<std::uint8_t> validity(data.size() / 8 + (data.size() % 8 != 0), 0);
        for (std::size_t row = 0; row < data.size(); ++row) {
            if (data[row].empty()) {
                std::visit([](auto& values) { values.emplace_back(); }, typed);
            } else {
                append_value(typed, data[row], row + 2, index + 1, definition);
                validity[row / 8] |= static_cast<std::uint8_t>(1U << (row % 8));
            }
        }
        columns.emplace_back(std::move(typed), std::move(validity));
    }
    return Table(Schema(std::move(definitions)), std::move(columns));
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

Table read_csv(std::istream& input, const Schema* explicit_schema, bool infer) {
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
        buffers.push_back(empty_storage(definition.type));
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

    if (infer && explicit_schema == nullptr) {
        return inferred_table(schema, std::move(buffers));
    }
    std::vector<Column> columns;
    columns.reserve(buffers.size());
    for (auto& buffer : buffers) {
        columns.emplace_back(std::move(buffer));
    }
    return Table(std::move(schema), std::move(columns));
}

Table read_csv_file(const std::filesystem::path& path, const Schema* schema, bool infer) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw Error(ErrorCode::file_open, "cannot open CSV file '" + path.string() + "'");
    }
    try {
        return read_csv(input, schema, infer);
    } catch (const Error& error) {
        throw Error(error.code(), path.string() + ": " + error.what());
    }
}

} // namespace stratum::detail
