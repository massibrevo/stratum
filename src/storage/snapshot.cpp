#include "storage/snapshot.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <fstream>
#include <limits>
#include <span>
#include <utility>

#include "storage/builder.hpp"

namespace stratum::detail {
namespace {

constexpr std::array magic{'S', 'T', 'R', 'A', 'T', 'U', 'M', '\1'};
constexpr std::size_t max_columns = 4096;
constexpr std::size_t max_name_bytes = 65536;
constexpr auto max_cell_bytes = 256U * 1024U * 1024U;
constexpr auto buffer_bytes = 64U * 1024U;
constexpr auto io_chunk = std::size_t{64} * 1024 * 1024;

static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
static_assert(sizeof(Boolean) == 1);

[[noreturn]] void malformed(std::string_view reason) {
    throw Error(ErrorCode::database_format, "invalid table file: " + std::string(reason));
}

class Writer {
  public:
    explicit Writer(const std::filesystem::path& path) {
        output_.rdbuf()->pubsetbuf(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
        output_.open(path, std::ios::binary | std::ios::trunc);
        if (!output_) {
            throw Error(ErrorCode::database_io, "cannot create table file '" + path.string() + "'");
        }
    }

    void bytes(std::span<const std::byte> data) {
        while (!data.empty()) {
            const auto part = data.first(std::min(data.size(), io_chunk));
            if (!output_.write(reinterpret_cast<const char*>(part.data()),
                               static_cast<std::streamsize>(part.size()))) {
                throw Error(ErrorCode::database_io, "could not write table file");
            }
            data = data.subspan(part.size());
        }
    }

    void byte(std::uint8_t value) { bytes(std::as_bytes(std::span(&value, 1))); }

    void integer(std::uint64_t value) {
        std::array<std::uint8_t, 8> bytes_le{};
        for (auto& byte_value : bytes_le) {
            byte_value = static_cast<std::uint8_t>(value & 0xFF);
            value >>= 8;
        }
        bytes(std::as_bytes(std::span(bytes_le)));
    }

    void string(std::string_view value, std::size_t max_size) {
        if (value.size() > max_size) {
            throw Error(ErrorCode::constraint, "text exceeds the table format size limit");
        }
        integer(value.size());
        bytes(std::as_bytes(std::span(value)));
    }

    void close() {
        output_.close();
        if (!output_) {
            throw Error(ErrorCode::database_io, "could not close the table file after writing");
        }
    }

  private:
    std::array<char, buffer_bytes> buffer_{};
    std::ofstream output_;
};

class Reader {
  public:
    explicit Reader(const std::filesystem::path& path) {
        input_.rdbuf()->pubsetbuf(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
        input_.open(path, std::ios::binary | std::ios::ate);
        if (!input_) {
            throw Error(ErrorCode::database_io, "cannot open table file '" + path.string() + "'");
        }
        const auto size = input_.tellg();
        if (size < 0 || !input_.seekg(0)) {
            throw Error(ErrorCode::database_io, "cannot determine table file size");
        }
        remaining_ = static_cast<std::uint64_t>(size);
    }

    void expect(std::size_t count, std::size_t width = 1) const {
        if (count > remaining_ / width) {
            malformed("unexpected end of file or invalid size");
        }
    }

    void bytes(std::span<std::byte> data) {
        expect(data.size());
        remaining_ -= data.size();
        while (!data.empty()) {
            const auto part = data.first(std::min(data.size(), io_chunk));
            if (!input_.read(reinterpret_cast<char*>(part.data()),
                             static_cast<std::streamsize>(part.size()))) {
                malformed("could not read table data");
            }
            data = data.subspan(part.size());
        }
    }

    [[nodiscard]] std::uint8_t byte() {
        std::uint8_t value{};
        bytes(std::as_writable_bytes(std::span(&value, 1)));
        return value;
    }

    [[nodiscard]] std::uint64_t integer() {
        std::array<std::uint8_t, 8> bytes_le{};
        bytes(std::as_writable_bytes(std::span(bytes_le)));
        std::uint64_t value{};
        for (auto it = bytes_le.rbegin(); it != bytes_le.rend(); ++it) {
            value = (value << 8) | *it;
        }
        return value;
    }

    [[nodiscard]] std::size_t count(std::size_t max_size) {
        const auto value = integer();
        if (value > max_size) {
            malformed("size exceeds the table format limit");
        }
        return static_cast<std::size_t>(value);
    }

    [[nodiscard]] std::string string(std::size_t max_size) {
        const auto size = count(max_size);
        expect(size);
        std::string value(size, '\0');
        bytes(std::as_writable_bytes(std::span(value)));
        return value;
    }

    [[nodiscard]] bool at_end() const noexcept { return remaining_ == 0; }

  private:
    std::array<char, buffer_bytes> buffer_{};
    std::ifstream input_;
    std::uint64_t remaining_ = 0;
};

constexpr std::array types{DataType::int64, DataType::double_precision, DataType::boolean,
                           DataType::string};

std::uint8_t type_id(DataType type) {
    for (std::size_t index = 0; index < types.size(); ++index) {
        if (types[index] == type) {
            return static_cast<std::uint8_t>(index);
        }
    }
    throw Error(ErrorCode::invalid_table, "unsupported persisted type");
}

template <ColumnValue T> void write_values(Writer& writer, std::span<const T> data) {
    if constexpr (std::same_as<T, std::string>) {
        for (const auto& value : data) {
            writer.string(value, max_cell_bytes);
        }
    } else if constexpr (std::endian::native == std::endian::little || std::same_as<T, Boolean>) {
        writer.bytes(std::as_bytes(data));
    } else {
        for (const auto value : data) {
            writer.integer(std::bit_cast<std::uint64_t>(value));
        }
    }
}

template <ColumnValue T> void read_values(Reader& reader, std::vector<T>& data, std::size_t rows) {
    reader.expect(rows, std::same_as<T, Boolean> ? 1 : 8);
    if constexpr (std::same_as<T, std::string>) {
        data.reserve(rows);
        for (std::size_t row = 0; row < rows; ++row) {
            data.push_back(reader.string(max_cell_bytes));
        }
    } else {
        data.resize(rows);
        if constexpr (std::endian::native == std::endian::little || std::same_as<T, Boolean>) {
            reader.bytes(std::as_writable_bytes(std::span(data)));
        } else {
            for (auto& value : data) {
                value = std::bit_cast<T>(reader.integer());
            }
        }
        if constexpr (std::same_as<T, Boolean>) {
            for (const auto value : data) {
                if (value != Boolean::false_value && value != Boolean::true_value) {
                    malformed("invalid Boolean value");
                }
            }
        } else if constexpr (std::same_as<T, double>) {
            for (const auto value : data) {
                if (!std::isfinite(value)) {
                    malformed("non-finite floating point value");
                }
            }
        }
    }
}

struct Header {
    TableSummary table;
    std::vector<std::uint8_t> bitmaps;
};

Header read_header(Reader& reader) {
    std::array<char, magic.size()> actual{};
    reader.bytes(std::as_writable_bytes(std::span(actual)));
    if (actual != magic) {
        malformed("unrecognized table signature or version");
    }
    const auto rows = reader.count(std::numeric_limits<std::size_t>::max());
    const auto width = reader.count(max_columns);
    if (width == 0)
        malformed("missing columns");

    std::vector<ColumnDefinition> definitions;
    std::vector<std::uint8_t> bitmaps;
    definitions.reserve(width);
    bitmaps.reserve(width);
    std::size_t bytes_per_row = 0;
    for (std::size_t index = 0; index < width; ++index) {
        auto name = reader.string(max_name_bytes);
        const auto type = reader.byte();
        const auto flags = reader.byte();
        if (type >= types.size() || flags > 3 || flags == 2 || (rows == 0 && (flags & 2) != 0)) {
            malformed("invalid column metadata");
        }
        const auto kind = types[type];
        bytes_per_row += kind == DataType::boolean ? 1U : 8U;
        definitions.push_back({std::move(name), kind, (flags & 1) != 0});
        bitmaps.push_back(static_cast<std::uint8_t>((flags & 2) != 0));
    }
    reader.expect(rows, bytes_per_row);
    try {
        return {{Schema(std::move(definitions)), rows}, std::move(bitmaps)};
    } catch (const Error& error) {
        malformed(error.what());
    }
}

} // namespace

void write_table(const std::filesystem::path& path, const Table& table) {
    if (table.schema().size() > max_columns) {
        throw Error(ErrorCode::constraint, "table has too many columns to persist");
    }
    Writer writer(path);
    writer.bytes(std::as_bytes(std::span(magic)));
    writer.integer(table.row_count());
    writer.integer(table.schema().size());
    const auto columns = table.schema().columns();
    for (std::size_t index = 0; index < columns.size(); ++index) {
        const auto& column = table.column(index);
        const auto bitmap = column.validity();
        writer.string(columns[index].name, max_name_bytes);
        writer.byte(type_id(columns[index].type));
        writer.byte(static_cast<std::uint8_t>((columns[index].nullable ? 1U : 0U) |
                                              (bitmap.empty() ? 0U : 2U)));
    }
    for (std::size_t index = 0; index < columns.size(); ++index) {
        const auto& column = table.column(index);
        writer.bytes(std::as_bytes(column.validity()));
        switch (column.type()) {
        case DataType::int64:
            write_values(writer, column.values<std::int64_t>());
            break;
        case DataType::double_precision:
            write_values(writer, column.values<double>());
            break;
        case DataType::boolean:
            write_values(writer, column.values<Boolean>());
            break;
        case DataType::string:
            write_values(writer, column.values<std::string>());
            break;
        }
    }
    writer.close();
}

TableSummary read_table_summary(const std::filesystem::path& path) {
    Reader reader(path);
    auto header = read_header(reader);
    return std::move(header.table);
}

Table read_table(const std::filesystem::path& path) {
    Reader reader(path);
    auto header = read_header(reader);
    const auto rows = header.table.rows;
    const auto definitions = header.table.schema.columns();
    std::vector<Column> columns;
    columns.reserve(definitions.size());
    for (std::size_t index = 0; index < definitions.size(); ++index) {
        std::vector<std::uint8_t> bitmap;
        if (header.bitmaps[index] != 0) {
            const auto size = rows / 8 + (rows % 8 != 0);
            reader.expect(size);
            bitmap.resize(size);
            reader.bytes(std::as_writable_bytes(std::span(bitmap)));
        }
        auto data = empty_storage(definitions[index].type);
        std::visit([&](auto& values) { read_values(reader, values, rows); }, data);
        try {
            columns.emplace_back(std::move(data), std::move(bitmap));
        } catch (const Error& error) {
            malformed(error.what());
        }
    }
    if (!reader.at_end())
        malformed("trailing bytes");
    return Table(std::move(header.table.schema), std::move(columns));
}

} // namespace stratum::detail
