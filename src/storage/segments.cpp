#include "storage/segments.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <utility>

#include "storage/checksum.hpp"
#include "storage/files.hpp"

namespace stratum::detail {
namespace {

constexpr std::string_view signature = "STRATUM SEGMENTS 1\n";
constexpr std::size_t max_manifest_bytes = 64U * 1024U * 1024U;
constexpr std::size_t max_columns = 4096;
constexpr std::array types{DataType::int64, DataType::double_precision, DataType::boolean,
                           DataType::string, DataType::vector};

[[noreturn]] void malformed(const char* reason) {
    throw Error(ErrorCode::database_format, std::string("invalid segment manifest: ") + reason);
}

[[noreturn]] void bad_memory() {
    throw Error(ErrorCode::resource_limit,
                "query exceeded the memory budget reading a column block");
}

std::uint32_t checksum(std::string_view data) {
    Checksum sum;
    sum.add(std::as_bytes(std::span(data)));
    return sum.value();
}

bool valid_segment(std::string_view name) {
    return name.size() > 10 && name.size() <= 80 && name.starts_with("block-") &&
           name.ends_with(".blk") &&
           std::ranges::all_of(name.substr(6, name.size() - 10),
                               [](char c) { return (c >= '0' && c <= '9') || c == '-'; });
}

std::string block_name() {
    static std::atomic_uint64_t sequence = 0;
    const auto ticks = std::chrono::system_clock::now().time_since_epoch().count();
    return "block-" + std::to_string(ticks) + "-" +
           std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".blk";
}

template <typename T> std::optional<ColumnRange> range(const Column& column) {
    const auto values = column.values<T>();
    std::optional<std::pair<T, T>> bounds;
    for (std::size_t row = 0; row < values.size(); ++row) {
        if (column.null_at(row))
            continue;
        const auto item = values[row];
        if (!bounds)
            bounds.emplace(item, item);
        else {
            bounds->first = std::min(bounds->first, item);
            bounds->second = std::max(bounds->second, item);
        }
    }
    if (!bounds)
        return std::nullopt;
    return ColumnRange{std::bit_cast<std::uint64_t>(bounds->first),
                       std::bit_cast<std::uint64_t>(bounds->second)};
}

bool valid_range(DataType type, const ColumnRange& range) {
    if (type == DataType::int64)
        return std::bit_cast<std::int64_t>(range.min) <= std::bit_cast<std::int64_t>(range.max);
    if (type != DataType::double_precision)
        return false;
    const auto min = std::bit_cast<double>(range.min);
    const auto max = std::bit_cast<double>(range.max);
    return std::isfinite(min) && std::isfinite(max) && min <= max;
}

} // namespace

Value decode_bound(DataType type, std::uint64_t bits) {
    if (type == DataType::int64)
        return std::bit_cast<std::int64_t>(bits);
    return std::bit_cast<double>(bits);
}

bool same_schema(const Schema& a, const Schema& b) {
    return std::ranges::equal(a.columns(), b.columns(),
                              [](const ColumnDefinition& x, const ColumnDefinition& y) {
                                  return x.name == y.name && x.type == y.type &&
                                         x.nullable == y.nullable && x.dimensions == y.dimensions;
                              });
}

std::size_t row_memory(std::span<const Value> row) {
    auto bytes = row.size_bytes();
    for (const auto& cell : row) {
        if (const auto* string = std::get_if<std::string>(&cell)) {
            if (string->size() > std::numeric_limits<std::size_t>::max() - bytes)
                throw Error(ErrorCode::resource_limit, "row exceeds addressable size");
            bytes += string->size();
        } else if (const auto* vector = std::get_if<DenseVector>(&cell)) {
            const auto size = vector->elements().size_bytes();
            if (size > std::numeric_limits<std::size_t>::max() - bytes)
                throw Error(ErrorCode::resource_limit, "row exceeds addressable size");
            bytes += size;
        }
    }
    return bytes;
}

bool is_segmented(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw Error(ErrorCode::database_io, "cannot open table file '" + path.string() + "'");
    std::array<char, signature.size()> bytes{};
    return input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) &&
           std::string_view(bytes.data(), bytes.size()) == signature;
}

Manifest read_manifest(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 0 || size > static_cast<std::streamoff>(max_manifest_bytes) || !file.seekg(0))
        malformed("unreadable file or invalid size");
    std::string data(static_cast<std::size_t>(size), '\0');
    if (!file.read(data.data(), static_cast<std::streamsize>(data.size())) ||
        !std::string_view(data).starts_with(signature) || data.size() < signature.size() + 4)
        malformed("invalid signature or truncated data");
    const auto body_size = data.size() - 4;
    std::uint32_t crc = 0;
    for (unsigned byte = 0; byte < 4; ++byte)
        crc |= static_cast<std::uint32_t>(static_cast<unsigned char>(data[body_size + byte]))
               << (8 * byte);
    if (checksum(std::string_view(data).substr(0, body_size)) != crc)
        malformed("checksum mismatch");
    std::istringstream input(data.substr(signature.size(), body_size - signature.size()));
    input.imbue(std::locale::classic());
    std::size_t width = 0;
    std::size_t count = 0;
    if (!(input >> width >> count) || width == 0 || width > max_columns ||
        count > body_size / (width * 2 + 12))
        malformed("invalid width or block count");
    std::vector<ColumnDefinition> schema;
    schema.reserve(width);
    for (std::size_t index = 0; index < width; ++index) {
        std::string name;
        std::size_t type = 0;
        bool nullable = false;
        if (!(input >> std::quoted(name) >> type >> nullable) || name.size() > 65536 ||
            type >= types.size())
            malformed("invalid column schema");
        std::size_t dimensions = 0;
        if (types[type] == DataType::vector &&
            (!(input >> dimensions) || dimensions > max_vector_dimensions))
            malformed("invalid vector dimensions");
        schema.push_back({std::move(name), types[type], nullable, dimensions});
    }
    std::vector<Segment> blocks;
    blocks.reserve(count);
    std::size_t begin = 0;
    for (std::size_t index = 0; index < count; ++index) {
        Segment block;
        if (!(input >> block.name >> block.end) || !valid_segment(block.name) ||
            block.end <= begin || block.end - begin > segment_rows)
            malformed("invalid block descriptor");
        begin = block.end;
        block.ranges.resize(width);
        for (std::size_t column = 0; column < width; ++column) {
            bool present = false;
            if (!(input >> present))
                malformed("invalid statistic flag");
            if (present) {
                ColumnRange bounds{};
                if (!(input >> bounds.min >> bounds.max) ||
                    !valid_range(schema[column].type, bounds))
                    malformed("invalid statistic value or bounds");
                block.ranges[column] = bounds;
            }
        }
        blocks.push_back(std::move(block));
    }
    input >> std::ws;
    if (!input.eof())
        malformed("trailing data");
    try {
        return {Schema(std::move(schema)), std::move(blocks), data.size()};
    } catch (const Error&) {
        malformed("invalid schema");
    }
}

void write_manifest(const std::filesystem::path& path, const Manifest& manifest) {
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << signature << manifest.schema.size() << ' ' << manifest.blocks.size() << '\n';
    for (const auto& column : manifest.schema.columns()) {
        const auto type = std::ranges::find(types, column.type) - types.begin();
        stream << std::quoted(column.name) << ' ' << type << ' ' << column.nullable;
        if (column.type == DataType::vector)
            stream << ' ' << column.dimensions;
        stream << '\n';
    }
    for (const auto& block : manifest.blocks) {
        stream << block.name << ' ' << block.end;
        for (const auto& stats : block.ranges) {
            if (stats)
                stream << " 1 " << stats->min << ' ' << stats->max;
            else
                stream << " 0";
        }
        stream << '\n';
    }
    auto data = std::move(stream).str();
    if (data.size() > max_manifest_bytes - 4)
        throw Error(ErrorCode::resource_limit, "table segment metadata exceeds 64 MiB");
    const auto crc = checksum(data);
    for (unsigned byte = 0; byte < 4; ++byte)
        data.push_back(static_cast<char>((crc >> (8 * byte)) & 0xFFU));
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(data.data(), static_cast<std::streamsize>(data.size()));
    output.close();
    if (!output)
        throw Error(ErrorCode::database_io, "could not write table manifest");
}

std::filesystem::path segment_path(const std::filesystem::path& directory, const Segment& segment) {
    return directory / segment_directory / segment.name;
}

std::unique_ptr<TableSnapshot> open_segment(const std::filesystem::path& directory,
                                            const Manifest& manifest, std::size_t index) {
    const auto& segment = manifest.blocks.at(index);
    const auto begin = index == 0 ? 0 : manifest.blocks[index - 1].end;
    const auto path = segment_path(directory, segment);
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(path.parent_path())) ||
        !std::filesystem::is_regular_file(std::filesystem::symlink_status(path)))
        malformed("missing or non-regular block");
    auto snapshot = std::make_unique<TableSnapshot>(path);
    if (!snapshot->checksummed() || snapshot->summary().rows != segment.end - begin ||
        !same_schema(snapshot->summary().schema, manifest.schema))
        malformed("block does not match the manifest");
    return snapshot;
}

SegmentWriter::SegmentWriter(std::filesystem::path target, Manifest manifest)
    : target_(std::move(target)), manifest_(std::move(manifest)) {}

void SegmentWriter::add(const Table& table) {
    if (!same_schema(table.schema(), manifest_.schema) || table.row_count() > segment_rows)
        throw Error(ErrorCode::constraint, "invalid schema or row count for a table block");
    if (table.row_count() == 0)
        return;
    if (table.row_count() > std::numeric_limits<std::size_t>::max() - manifest_.rows())
        throw Error(ErrorCode::constraint, "table has too many rows");
    Segment block{block_name(), manifest_.rows() + table.row_count(), {}};
    auto path = segment_path(target_.parent_path(), block);
    std::filesystem::create_directory(path.parent_path());
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(path.parent_path())))
        throw Error(ErrorCode::database_format, "segment directory must be an ordinary directory");
    while (std::filesystem::exists(std::filesystem::symlink_status(path))) {
        block.name = block_name();
        path = segment_path(target_.parent_path(), block);
    }
    block.ranges.reserve(table.schema().size());
    for (std::size_t index = 0; index < table.schema().size(); ++index) {
        const auto& column = table.column(index);
        if (column.type() == DataType::int64)
            block.ranges.push_back(range<std::int64_t>(column));
        else if (column.type() == DataType::double_precision)
            block.ranges.push_back(range<double>(column));
        else
            block.ranges.emplace_back();
    }
    write_table(path, table, true);
    sync_file(path);
    manifest_.blocks.push_back(std::move(block));
}

void SegmentWriter::commit() {
    const auto directory = target_.parent_path();
    if (!manifest_.blocks.empty())
        sync_directory(directory / segment_directory);
    const auto temporary = directory / ".stratum.pending";
    write_manifest(temporary, manifest_);
    publish_file(temporary, target_);
}

SegmentedTable::SegmentedTable(const std::filesystem::path& path)
    : directory_(path.parent_path()), manifest_(read_manifest(path)),
      loaded_(manifest_.schema.size()) {}

std::unique_ptr<TableSnapshot> SegmentedTable::open(std::size_t index) const {
    return open_segment(directory_, manifest_, index);
}

Value SegmentedTable::value(std::size_t column, std::size_t row) {
    if (!current_ || row < current_begin_ || row >= current_end_) {
        if (current_)
            previous_bytes_ += current_->bytes_read();
        current_.reset();
        const auto found = std::ranges::upper_bound(manifest_.blocks, row, {}, &Segment::end);
        if (found == manifest_.blocks.end())
            throw Error(ErrorCode::out_of_range, "row does not belong to a table block");
        const auto index = static_cast<std::size_t>(found - manifest_.blocks.begin());
        current_ = open(index);
        current_begin_ = index == 0 ? 0 : manifest_.blocks[index - 1].end;
        current_end_ = found->end;
        decoded_ = 0;
        std::fill(loaded_.begin(), loaded_.end(), false);
    }
    if (!loaded_[column]) {
        const auto bytes = current_->column_memory(column);
        if (memory_limit_ && bytes > *memory_limit_ - decoded_)
            bad_memory();
        decoded_ += bytes;
        loaded_[column] = true;
    }
    return current_->column(column).value_at(row - current_begin_);
}

std::uint64_t SegmentedTable::bytes_read() const {
    return previous_bytes_ + (current_ ? current_->bytes_read() : 0) + manifest_.bytes_read;
}

void SegmentedTable::verify() const {
    for (std::size_t index = 0; index < manifest_.blocks.size(); ++index) {
        const auto block = open(index);
        for (std::size_t column = 0; column < manifest_.schema.size(); ++column)
            (void)block->column(column);
    }
}

} // namespace stratum::detail
