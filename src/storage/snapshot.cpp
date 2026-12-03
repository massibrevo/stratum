#include "storage/snapshot.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <utility>

#include "storage/builder.hpp"
#include "storage/checksum.hpp"

namespace stratum::detail {
namespace {

constexpr std::array magic{'S', 'T', 'R', 'A', 'T', 'U', 'M'};
constexpr std::uint8_t indexed_version = 2;
constexpr std::uint8_t checksum_version = 3;
constexpr std::uint64_t checksum_bytes = 8;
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
        if (checksum_)
            checksum_->add(data);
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

    void start_checksum() { checksum_.emplace(); }
    void finish_checksum() {
        const auto value = checksum_->value();
        checksum_.reset();
        integer(value);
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
    std::optional<Checksum> checksum_;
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
        size_ = static_cast<std::uint64_t>(size);
        end_ = size_;
    }

    void expect(std::uint64_t count, std::size_t width = 1) const {
        if (count > (end_ - position_) / width) {
            malformed("unexpected end of file or invalid size");
        }
    }

    void bytes(std::span<std::byte> data) {
        expect(data.size());
        const auto size = data.size();
        while (!data.empty()) {
            const auto part = data.first(std::min(data.size(), io_chunk));
            if (!input_.read(reinterpret_cast<char*>(part.data()),
                             static_cast<std::streamsize>(part.size()))) {
                malformed("could not read table data");
            }
            if (checksum_)
                checksum_->add(part);
            data = data.subspan(part.size());
        }
        position_ += size;
        bytes_read_ += size;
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

    void range(std::uint64_t offset, std::uint64_t size) {
        if (offset > size_ || size > size_ - offset)
            malformed("column exceeds the file size");
        if (offset != position_ && !input_.seekg(static_cast<std::streamoff>(offset))) {
            malformed("could not seek to the column");
        }
        position_ = offset;
        end_ = offset + size;
    }

    void start_checksum() { checksum_.emplace(); }
    void verify_checksum() {
        const auto value = checksum_->value();
        checksum_.reset();
        if (integer() != value)
            malformed("column checksum mismatch");
    }

    [[nodiscard]] bool at_end() const noexcept { return position_ == end_; }
    [[nodiscard]] std::uint64_t position() const noexcept { return position_; }
    [[nodiscard]] std::uint64_t file_size() const noexcept { return size_; }
    [[nodiscard]] std::uint64_t bytes_read() const noexcept { return bytes_read_; }

  private:
    std::array<char, buffer_bytes> buffer_{};
    std::ifstream input_;
    std::uint64_t size_ = 0;
    std::uint64_t position_ = 0;
    std::uint64_t end_ = 0;
    std::uint64_t bytes_read_ = 0;
    std::optional<Checksum> checksum_;
};

constexpr std::array types{DataType::int64, DataType::double_precision, DataType::boolean,
                           DataType::string, DataType::vector};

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
    } else if constexpr (std::same_as<T, DenseVector>) {
        for (const auto& vector : data) {
            writer.integer(vector.elements().size());
            write_values(writer, vector.elements());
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
    } else if constexpr (std::same_as<T, DenseVector>) {
        data.reserve(rows);
        for (std::size_t row = 0; row < rows; ++row) {
            const auto width = reader.count(max_vector_dimensions);
            if (width == 0) {
                data.emplace_back();
                continue;
            }
            std::vector<double> elements;
            read_values(reader, elements, width);
            data.emplace_back(std::move(elements));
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

struct Block {
    bool bitmap;
    std::uint64_t size = 0;
    std::uint64_t offset = 0;
};

struct Header {
    TableSummary table;
    std::vector<Block> blocks;
    bool indexed;
    bool checksummed;
};

std::size_t bitmap_size(std::size_t rows) { return rows / 8 + (rows % 8 != 0); }

std::size_t slot_width(DataType type) { return type == DataType::boolean ? 1 : 8; }

std::uint64_t payload_size(const Column& column) {
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    auto size = static_cast<std::uint64_t>(column.validity().size());
    const auto width = slot_width(column.type());
    if (column.size() > (maximum - size) / width) {
        throw Error(ErrorCode::constraint, "column payload is too large");
    }
    size += static_cast<std::uint64_t>(column.size()) * width;
    if (column.type() == DataType::string) {
        for (const auto& text : column.values<std::string>()) {
            if (text.size() > max_cell_bytes || text.size() > maximum - size) {
                throw Error(ErrorCode::constraint, "text exceeds the table format size limit");
            }
            size += text.size();
        }
    }
    if (column.type() == DataType::vector) {
        for (const auto& vector : column.values<DenseVector>()) {
            const auto bytes = vector.elements().size_bytes();
            if (bytes > maximum - size)
                throw Error(ErrorCode::constraint,
                            "vector payload exceeds the table format size limit");
            size += bytes;
        }
    }
    return size;
}

Header read_header(Reader& reader) {
    std::array<char, magic.size()> actual{};
    reader.bytes(std::as_writable_bytes(std::span(actual)));
    const auto version = reader.byte();
    if (actual != magic ||
        (version != 1 && version != indexed_version && version != checksum_version)) {
        malformed("unrecognized table signature or version");
    }
    const bool indexed = version >= indexed_version;
    const bool checksummed = version == checksum_version;
    const auto rows = reader.count(std::numeric_limits<std::size_t>::max());
    const auto width = reader.count(max_columns);
    if (width == 0)
        malformed("missing columns");

    std::vector<ColumnDefinition> definitions;
    std::vector<Block> blocks;
    definitions.reserve(width);
    blocks.reserve(width);
    std::size_t bytes_per_row = 0;
    std::uint64_t indexed_bytes = 0;
    for (std::size_t index = 0; index < width; ++index) {
        auto name = reader.string(max_name_bytes);
        const auto type = reader.byte();
        const auto flags = reader.byte();
        if (type >= types.size() || flags > 3 || flags == 2 || (rows == 0 && (flags & 2) != 0)) {
            malformed("invalid column metadata");
        }
        const auto kind = types[type];
        const auto item_width = slot_width(kind);
        bytes_per_row += item_width;
        std::size_t dimensions = 0;
        if (kind == DataType::vector) {
            if (!indexed)
                malformed("vectors require indexed column payloads");
            dimensions = reader.count(max_vector_dimensions);
        }
        definitions.push_back({std::move(name), kind, (flags & 1) != 0, dimensions});
        Block block{(flags & 2) != 0};
        if (indexed) {
            block.size = reader.integer();
            const auto bitmap_bytes =
                (block.bitmap ? bitmap_size(rows) : 0) + (checksummed ? checksum_bytes : 0);
            if (block.size < bitmap_bytes || rows > (block.size - bitmap_bytes) / item_width ||
                (((kind != DataType::string && kind != DataType::vector) || rows == 0) &&
                 block.size - bitmap_bytes != static_cast<std::uint64_t>(rows) * item_width)) {
                malformed("invalid length for a column payload");
            }
            if (block.size > std::numeric_limits<std::uint64_t>::max() - indexed_bytes) {
                malformed("column lengths overflow");
            }
            indexed_bytes += block.size;
        }
        blocks.push_back(block);
    }
    if (indexed) {
        // Count bounds against the original file before computing absolute offsets.
        reader.expect(indexed_bytes);
        auto offset = reader.position();
        for (auto& block : blocks) {
            block.offset = offset;
            offset += block.size;
        }
        if (offset != reader.file_size())
            malformed("trailing bytes");
    } else {
        reader.expect(rows, bytes_per_row);
    }
    try {
        return {{Schema(std::move(definitions)), rows}, std::move(blocks), indexed, checksummed};
    } catch (const Error& error) {
        malformed(error.what());
    }
}

Column read_column(Reader& reader, const Header& header, std::size_t index) {
    const auto& block = header.blocks[index];
    const auto rows = header.table.rows;
    if (header.indexed)
        reader.range(block.offset, block.size - (header.checksummed ? checksum_bytes : 0));
    if (header.checksummed)
        reader.start_checksum();
    std::vector<std::uint8_t> bitmap;
    if (block.bitmap) {
        const auto size = bitmap_size(rows);
        reader.expect(size);
        bitmap.resize(size);
        reader.bytes(std::as_writable_bytes(std::span(bitmap)));
    }
    auto data = empty_storage(header.table.schema.columns()[index].type);
    std::visit([&](auto& values) { read_values(reader, values, rows); }, data);
    if (header.indexed && !reader.at_end())
        malformed("trailing bytes in column payload");
    if (header.checksummed) {
        reader.range(block.offset + block.size - checksum_bytes, checksum_bytes);
        reader.verify_checksum();
    }
    try {
        Column column(std::move(data), std::move(bitmap));
        const auto dimensions = header.table.schema.columns()[index].dimensions;
        if (dimensions != 0) {
            const auto vectors = column.values<DenseVector>();
            for (std::size_t row = 0; row < vectors.size(); ++row) {
                if (!column.null_at(row) && vectors[row].elements().size() != dimensions)
                    malformed("vector dimensions do not match the column");
            }
        }
        return column;
    } catch (const Error& error) {
        malformed(error.what());
    }
}

} // namespace

void write_table(const std::filesystem::path& path, const Table& table, bool checksummed) {
    if (table.schema().size() > max_columns) {
        throw Error(ErrorCode::constraint, "table has too many columns to persist");
    }
    Writer writer(path);
    writer.bytes(std::as_bytes(std::span(magic)));
    writer.byte(checksummed ? checksum_version : indexed_version);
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
        if (column.type() == DataType::vector)
            writer.integer(columns[index].dimensions);
        const auto size = payload_size(column);
        if (checksummed && size > std::numeric_limits<std::uint64_t>::max() - checksum_bytes)
            throw Error(ErrorCode::constraint, "column payload is too large");
        writer.integer(size + (checksummed ? checksum_bytes : 0));
    }
    for (std::size_t index = 0; index < columns.size(); ++index) {
        const auto& column = table.column(index);
        if (checksummed)
            writer.start_checksum();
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
        case DataType::vector:
            write_values(writer, column.values<DenseVector>());
            break;
        }
        if (checksummed)
            writer.finish_checksum();
    }
    writer.close();
}

struct TableSnapshot::Impl {
    explicit Impl(const std::filesystem::path& file)
        : reader(file), header(read_header(reader)), columns(header.blocks.size()) {}

    Reader reader;
    Header header;
    std::vector<std::optional<Column>> columns;
};

TableSnapshot::TableSnapshot(const std::filesystem::path& path)
    : impl_(std::make_unique<Impl>(path)) {}

TableSnapshot::~TableSnapshot() = default;

const TableSummary& TableSnapshot::summary() const { return impl_->header.table; }

bool TableSnapshot::indexed() const { return impl_->header.indexed; }
bool TableSnapshot::checksummed() const { return impl_->header.checksummed; }

std::uint64_t TableSnapshot::column_memory(std::size_t index) const {
    const auto& header = impl_->header;
    const auto payload = header.indexed ? header.blocks.at(index).size : impl_->reader.file_size();
    const auto rows = header.table.rows;
    const auto type = header.table.schema.columns()[index].type;
    const auto width = type == DataType::vector
                           ? sizeof(DenseVector) + sizeof(std::vector<double>) + 2 * sizeof(void*)
                           : sizeof(std::string);
    const auto count = header.indexed ? static_cast<std::uint64_t>(type == DataType::string ||
                                                                   type == DataType::vector)
                                      : header.table.schema.size();
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    return count == 0
               ? payload
               : (rows > (max - payload) / width / count ? max : payload + rows * width * count);
}

std::uint64_t TableSnapshot::bytes_read() const { return impl_->reader.bytes_read(); }

const Column& TableSnapshot::column(std::size_t index) {
    auto& column = impl_->columns.at(index);
    if (!column) {
        if (indexed()) {
            column.emplace(read_column(impl_->reader, impl_->header, index));
        } else {
            // Version 1 has no offsets for variable-width payloads.
            for (std::size_t current = 0; current < impl_->columns.size(); ++current) {
                impl_->columns[current].emplace(read_column(impl_->reader, impl_->header, current));
            }
            if (!impl_->reader.at_end())
                malformed("trailing bytes");
        }
    }
    return *column;
}

Table TableSnapshot::materialize() && {
    std::vector<Column> columns;
    columns.reserve(summary().schema.size());
    for (std::size_t index = 0; index < summary().schema.size(); ++index) {
        (void)column(index);
        columns.push_back(std::move(*impl_->columns[index]));
    }
    return Table(std::move(impl_->header.table.schema), std::move(columns));
}

Table read_table(const std::filesystem::path& path) { return TableSnapshot(path).materialize(); }

} // namespace stratum::detail
