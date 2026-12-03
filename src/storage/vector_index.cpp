#include "storage/vector_index.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <fstream>
#include <limits>
#include <numeric>
#include <random>
#include <utility>

#include "storage/checksum.hpp"

namespace stratum::detail {
namespace {

constexpr std::string_view signature = "STRATUM IVF 1\n";
constexpr std::size_t max_header = 64U * 1024U * 1024U;
constexpr std::size_t max_sample = 1024;
constexpr std::size_t iterations = 5;
using Vector = std::vector<double>;
using Word = std::array<std::byte, 8>;
using BlockId = std::pair<std::string, std::size_t>;

[[noreturn]] void malformed(std::string_view message) {
    throw Error(ErrorCode::database_format, "invalid vector index: " + std::string(message));
}

[[noreturn]] void too_large() {
    throw Error(ErrorCode::resource_limit, "vector index exceeds its memory budget");
}

Word encode(std::uint64_t value) {
    Word bytes{};
    for (auto& byte : bytes) {
        byte = static_cast<std::byte>(value & 0xFFU);
        value >>= 8;
    }
    return bytes;
}

std::uint64_t decode(std::span<const std::byte, 8> bytes) {
    std::uint64_t result = 0;
    for (auto it = bytes.rbegin(); it != bytes.rend(); ++it)
        result = (result << 8) | std::to_integer<unsigned>(*it);
    return result;
}

void add_word(std::vector<std::byte>& bytes, std::uint64_t value) {
    const auto word = encode(value);
    bytes.insert(bytes.end(), word.begin(), word.end());
}

void add_string(std::vector<std::byte>& bytes, std::string_view value) {
    add_word(bytes, value.size());
    const auto buffer = std::as_bytes(std::span(value));
    bytes.insert(bytes.end(), buffer.begin(), buffer.end());
}

class HeaderReader {
  public:
    explicit HeaderReader(std::span<const std::byte> bytes) : bytes_(bytes) {}

    std::uint64_t word() {
        if (bytes_.size() < 8)
            malformed("truncated metadata");
        const auto value = decode(bytes_.first<8>());
        bytes_ = bytes_.subspan(8);
        return value;
    }

    std::size_t size(std::size_t maximum) {
        const auto value = word();
        if (value > maximum)
            malformed("size out of range");
        return static_cast<std::size_t>(value);
    }

    std::string string(std::size_t maximum) {
        const auto length = size(maximum);
        if (length > bytes_.size())
            malformed("truncated string in metadata");
        const auto buffer = bytes_.first(length);
        bytes_ = bytes_.subspan(length);
        return std::string(reinterpret_cast<const char*>(buffer.data()), buffer.size());
    }

    [[nodiscard]] std::size_t remaining() const { return bytes_.size(); }

  private:
    std::span<const std::byte> bytes_;
};

std::uint32_t checksum(std::span<const std::byte> bytes) {
    Checksum digest;
    digest.add(bytes);
    return digest.value();
}

bool normalize(Vector& values) {
    double largest = 0;
    for (const auto value : values)
        largest = std::max(largest, std::abs(value));
    if (largest == 0)
        return false;
    double sum = 0;
    for (auto& value : values) {
        value /= largest;
        sum += value * value;
    }
    const auto norm = std::sqrt(sum);
    for (auto& value : values)
        value /= norm;
    return true;
}

std::optional<Vector> routing_vector(const Value& value, VectorMetric metric) {
    const auto* embedding = std::get_if<DenseVector>(&value);
    if (!embedding)
        return std::nullopt;
    const auto elements = embedding->elements();
    Vector result(elements.begin(), elements.end());
    if (metric == VectorMetric::cosine && !normalize(result))
        return std::nullopt;
    return result;
}

long double score(std::span<const double> a, std::span<const double> b, VectorMetric metric) {
    long double result = 0;
    if (metric == VectorMetric::cosine) {
        for (std::size_t index = 0; index < a.size(); ++index)
            result -= static_cast<long double>(a[index]) * b[index];
    } else {
        for (std::size_t index = 0; index < a.size(); ++index) {
            const auto delta = static_cast<long double>(a[index]) - b[index];
            result += delta * delta;
        }
    }
    return result;
}

std::size_t closest(std::span<const double> vector, const std::vector<Vector>& centers,
                    VectorMetric metric) {
    std::size_t best = 0;
    auto distance = score(vector, centers.front(), metric);
    for (std::size_t list = 1; list < centers.size(); ++list) {
        const auto current = score(vector, centers[list], metric);
        if (current < distance) {
            distance = current;
            best = list;
        }
    }
    return best;
}

std::vector<Vector> train(const std::vector<Vector>& sample, std::size_t lists,
                          VectorMetric metric) {
    std::vector<Vector> centers{sample.front()};
    std::vector<bool> used(sample.size(), false);
    used.front() = true;
    std::vector<long double> nearest(sample.size(), std::numeric_limits<long double>::infinity());
    while (centers.size() < lists) {
        std::optional<std::size_t> next;
        for (std::size_t index = 0; index < sample.size(); ++index) {
            if (used[index])
                continue;
            nearest[index] = std::min(nearest[index], score(sample[index], centers.back(), metric));
            if (!next || nearest[index] > nearest[*next])
                next = index;
        }
        used[*next] = true;
        centers.push_back(sample[*next]);
    }
    for (std::size_t iteration = 0; iteration < iterations; ++iteration) {
        std::vector<Vector> average(lists, Vector(sample.front().size()));
        std::vector<std::size_t> counts(lists);
        for (const auto& vector : sample) {
            const auto list = closest(vector, centers, metric);
            const auto weight = 1.0 / static_cast<double>(++counts[list]);
            for (std::size_t dimension = 0; dimension < vector.size(); ++dimension)
                average[list][dimension] =
                    std::lerp(average[list][dimension], vector[dimension], weight);
        }
        for (std::size_t list = 0; list < lists; ++list) {
            if (counts[list] > 0 && (metric != VectorMetric::cosine || normalize(average[list])))
                centers[list] = std::move(average[list]);
        }
    }
    return centers;
}

void write_bytes(std::ostream& output, std::span<const std::byte> bytes) {
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    if (!output)
        throw Error(ErrorCode::database_io, "could not write vector index");
}

void read_bytes(std::istream& input, std::span<std::byte> bytes) {
    if (!input.read(reinterpret_cast<char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size())))
        malformed("unexpected end of file");
}

std::uint64_t read_word(std::istream& input) {
    Word bytes{};
    read_bytes(input, bytes);
    return decode(bytes);
}

std::size_t header_size(std::string_view table, std::string_view column, const Manifest& manifest,
                        std::size_t lists, std::size_t dimensions, std::size_t limit) {
    limit = std::min(max_header, limit);
    auto size = table.size() + column.size() + (7 + lists * (2 + dimensions)) * sizeof(Word);
    if (size > limit)
        too_large();
    for (const auto& block : manifest.blocks) {
        const auto block_size = block.name.size() + 2 * sizeof(Word);
        if (block_size > limit - size)
            too_large();
        size += block_size;
    }
    return size;
}

template <typename CopyPrefix>
void write_index(const std::filesystem::path& path, std::string_view table, std::string_view column,
                 const Manifest& manifest, VectorMetric metric, const std::vector<Vector>& centers,
                 const std::vector<std::vector<std::size_t>>& postings, std::size_t size,
                 CopyPrefix&& copy_prefix) {
    const auto dimensions = centers.front().size();
    std::vector<std::byte> header;
    header.reserve(size);
    add_string(header, table);
    add_string(header, column);
    add_word(header, static_cast<std::uint8_t>(metric));
    add_word(header, dimensions);
    add_word(header, manifest.rows());
    add_word(header, manifest.blocks.size());
    add_word(header, centers.size());
    for (const auto& block : manifest.blocks) {
        add_string(header, block.name);
        add_word(header, block.end);
    }

    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    // Reserve room for metadata whose checksums are known only after copying the lists.
    output.seekp(static_cast<std::streamoff>(signature.size() + 2 * sizeof(Word) + size));
    for (std::size_t list = 0; list < centers.size(); ++list) {
        Checksum digest;
        const auto write_row = [&](std::size_t row) {
            const auto bytes = encode(row);
            digest.add(bytes);
            write_bytes(output, bytes);
        };
        const auto prefix_count = copy_prefix(list, write_row);
        for (const auto row : postings[list])
            write_row(row);
        add_word(header, prefix_count + postings[list].size());
        add_word(header, digest.value());
        for (const auto value : centers[list])
            add_word(header, std::bit_cast<std::uint64_t>(value));
    }
    output.seekp(0);
    write_bytes(output, std::as_bytes(std::span(signature)));
    write_bytes(output, encode(header.size()));
    write_bytes(output, encode(checksum(header)));
    write_bytes(output, header);
    output.close();
    if (!output)
        throw Error(ErrorCode::database_io, "could not close vector index");
}

struct Postings {
    std::vector<std::vector<std::size_t>> lists;
    std::size_t eligible = 0;
};

Postings collect_postings(std::size_t first, std::size_t end, const std::vector<Vector>& centers,
                          VectorMetric metric, const std::function<Value(std::size_t)>& read_row) {
    Postings postings{std::vector<std::vector<std::size_t>>(centers.size())};
    for (auto row = first; row < end; ++row) {
        if (const auto vector = routing_vector(read_row(row), metric)) {
            postings.lists[closest(*vector, centers, metric)].push_back(row);
            ++postings.eligible;
        }
    }
    return postings;
}

} // namespace

IndexBuildResult write_vector_index(const std::filesystem::path& path, std::string_view table,
                                    std::size_t column, const Manifest& manifest,
                                    VectorMetric metric, std::size_t lists, std::size_t memory,
                                    const std::function<Value(std::size_t)>& read_row) {
    const auto& definition = manifest.schema.columns()[column];
    const auto dimensions = definition.dimensions;
    if (definition.type != DataType::vector || dimensions == 0)
        throw Error(ErrorCode::sql_semantic, "IVF requires a fixed-width VECTOR column");
    if (lists == 0 || lists > max_ivf_lists)
        throw Error(ErrorCode::sql_semantic, "IVF lists must be in the range 1 to 128");

    const auto size = header_size(table, definition.name, manifest, lists, dimensions, memory / 4);
    const auto rows = manifest.rows();
    const auto vector_bytes = dimensions * sizeof(double) + sizeof(Vector) + 32;
    const auto overhead = vector_bytes * (2 * lists + 4);
    if (overhead > memory / 2 || rows > memory / 4 / (2 * sizeof(std::size_t)))
        too_large();
    const auto sample_capacity = std::min(max_sample, (memory / 2 - overhead) / vector_bytes);
    if (sample_capacity < lists)
        too_large();
    std::vector<Vector> sample;
    sample.reserve(sample_capacity);
    std::mt19937_64 generator(42);
    std::size_t eligible = 0;
    for (std::size_t row = 0; row < rows; ++row) {
        if (auto vector = routing_vector(read_row(row), metric)) {
            ++eligible;
            if (sample.size() < sample_capacity)
                sample.push_back(std::move(*vector));
            else {
                const auto chosen = generator() % eligible;
                if (chosen < sample.size())
                    sample[static_cast<std::size_t>(chosen)] = std::move(*vector);
            }
        }
    }
    if (sample.size() < lists)
        throw Error(ErrorCode::constraint,
                    "IVF needs at least one scorable vector per requested list");
    auto centers = train(sample, lists, metric);
    sample.clear();

    const auto postings = collect_postings(0, rows, centers, metric, read_row);
    write_index(path, table, definition.name, manifest, metric, centers, postings.lists, size,
                [](std::size_t, const auto&) { return 0U; });
    return {postings.eligible, rows * 2};
}

struct VectorIndex::Impl {
    struct List {
        std::uint64_t offset;
        std::size_t count;
        std::uint32_t digest;
    };

    Impl(const std::filesystem::path& path, std::size_t budget)
        : input(path, std::ios::binary | std::ios::ate) {
        const auto file_size = input.tellg();
        if (file_size < 0 || !input.seekg(0))
            throw Error(ErrorCode::database_io, "could not open vector index");
        std::array<char, signature.size()> magic{};
        read_bytes(input, std::as_writable_bytes(std::span(magic)));
        if (std::string_view(magic.data(), magic.size()) != signature)
            malformed("unrecognized signature");
        const auto length = read_word(input);
        const auto digest = read_word(input);
        constexpr auto prefix = signature.size() + 16;
        if (length > max_header || static_cast<std::uint64_t>(file_size) < prefix + length)
            malformed("invalid metadata length");
        if (length > budget / 3)
            too_large();
        std::vector<std::byte> bytes(static_cast<std::size_t>(length));
        read_bytes(input, bytes);
        logical_bytes = prefix + length;
        if (checksum(bytes) != digest)
            malformed("metadata checksum mismatch");
        HeaderReader header(bytes);
        table_name = header.string(63);
        column_name = header.string(65536);
        metric = static_cast<VectorMetric>(header.size(1));
        dimensions = header.size(max_vector_dimensions);
        rows = header.size(std::numeric_limits<std::size_t>::max());
        const auto blocks = header.size(header.remaining() / 16);
        const auto lists = header.size(max_ivf_lists);
        if (dimensions == 0 || lists == 0 || table_name.empty() || column_name.empty())
            malformed("invalid index metadata");
        generation.reserve(blocks);
        for (std::size_t block = 0; block < blocks; ++block) {
            auto name = header.string(80);
            const auto end = header.size(rows);
            if (name.empty() || end == 0 ||
                (!generation.empty() && end <= generation.back().second))
                malformed("invalid source snapshot");
            generation.emplace_back(std::move(name), end);
        }
        if (generation.empty() || generation.back().second != rows)
            malformed("source row count mismatch");
        auto offset = prefix + length;
        std::size_t indexed = 0;
        centers.reserve(lists);
        entries.reserve(lists);
        for (std::size_t list = 0; list < lists; ++list) {
            const auto count = header.size(rows - indexed);
            const auto crc = header.size(std::numeric_limits<std::uint32_t>::max());
            if (count > (static_cast<std::uint64_t>(file_size) - offset) / 8)
                malformed("invalid posting list length");
            entries.push_back({offset, count, static_cast<std::uint32_t>(crc)});
            offset += static_cast<std::uint64_t>(count) * 8U;
            indexed += count;
            if (dimensions > header.remaining() / 8)
                malformed("truncated centers");
            auto& center = centers.emplace_back();
            center.reserve(dimensions);
            for (std::size_t dimension = 0; dimension < dimensions; ++dimension) {
                const auto value = std::bit_cast<double>(header.word());
                if (!std::isfinite(value))
                    malformed("non-finite center");
                center.push_back(value);
            }
        }
        if (indexed == 0 || header.remaining() != 0 ||
            offset != static_cast<std::uint64_t>(file_size))
            malformed("invalid file length or empty index");
        retained = static_cast<std::size_t>(length) + blocks * sizeof(BlockId) +
                   lists * (sizeof(List) + sizeof(Vector));
        if (retained > budget)
            too_large();
    }

    template <typename Consumer> void read_list(std::size_t list, Consumer&& consume) {
        const auto& item = entries[list];
        if (!input.seekg(static_cast<std::streamoff>(item.offset)))
            malformed("could not seek to posting list");
        Checksum digest;
        std::uint64_t last = 0;
        for (std::size_t index = 0; index < item.count; ++index) {
            Word bytes{};
            read_bytes(input, bytes);
            digest.add(bytes);
            const auto row = decode(bytes);
            if (row >= rows || (index > 0 && row <= last))
                malformed("invalid or unsorted row identifier");
            last = row;
            consume(static_cast<std::size_t>(row));
        }
        logical_bytes += static_cast<std::uint64_t>(item.count) * 8U;
        if (digest.value() != item.digest)
            malformed("posting list checksum mismatch");
    }

    std::ifstream input;
    std::string table_name;
    std::string column_name;
    VectorMetric metric = VectorMetric::cosine;
    std::size_t dimensions = 0;
    std::size_t rows = 0;
    std::size_t retained = 0;
    std::vector<BlockId> generation;
    std::vector<Vector> centers;
    std::vector<List> entries;
    std::uint64_t logical_bytes = 0;
};

VectorIndex::VectorIndex(const std::filesystem::path& path, std::size_t metadata_budget)
    : impl_(std::make_unique<Impl>(path, metadata_budget)) {}
VectorIndex::~VectorIndex() = default;
std::string_view VectorIndex::table() const { return impl_->table_name; }
std::string_view VectorIndex::column() const { return impl_->column_name; }
VectorMetric VectorIndex::metric() const { return impl_->metric; }
std::size_t VectorIndex::dimensions() const { return impl_->dimensions; }
std::size_t VectorIndex::lists() const { return impl_->entries.size(); }
std::size_t VectorIndex::rows() const { return impl_->rows; }
std::size_t VectorIndex::memory() const { return impl_->retained; }
std::uint64_t VectorIndex::bytes_read() const { return impl_->logical_bytes; }

std::optional<std::size_t> VectorIndex::covered_rows(const Manifest& manifest) const {
    const auto column_index = manifest.schema.find(column());
    if (!column_index || manifest.blocks.empty())
        return std::nullopt;
    const auto& definition = manifest.schema.columns()[*column_index];
    if (definition.type != DataType::vector || definition.dimensions != dimensions())
        return std::nullopt;
    const auto blocks = std::min(impl_->generation.size(), manifest.blocks.size());
    const auto equal = std::ranges::equal(
        std::span(impl_->generation).first(blocks), std::span(manifest.blocks).first(blocks),
        [](const BlockId& indexed, const Segment& block) {
            return indexed.first == block.name && indexed.second == block.end;
        });
    if (!equal)
        return std::nullopt;
    return std::min(rows(), manifest.rows());
}

IndexBuildResult VectorIndex::refresh(const std::filesystem::path& path, const Manifest& manifest,
                                       std::size_t memory, std::size_t max_rows,
                                       const std::function<Value(std::size_t)>& read_row) {
    if (covered_rows(manifest) != rows())
        throw Error(ErrorCode::sql_semantic,
                    "vector index is stale. Rebuild it with CREATE OR REPLACE INDEX");
    const auto appended = manifest.rows() - rows();
    if (appended == 0)
        return {0, 0};
    if (appended > max_rows)
        throw Error(ErrorCode::resource_limit, "query exceeded the row scan limit");
    if (this->memory() > memory / 4 || appended > memory / 4 / (2 * sizeof(std::size_t)))
        too_large();
    const auto size = header_size(table(), column(), manifest, lists(), dimensions(), memory / 4);
    const auto postings = collect_postings(rows(), manifest.rows(), impl_->centers, metric(), read_row);
    write_index(path, table(), column(), manifest, metric(), impl_->centers, postings.lists, size,
                [&](std::size_t list, const auto& consume) {
                    impl_->read_list(list, consume);
                    return impl_->entries[list].count;
                });
    return {postings.eligible, appended};
}

std::vector<std::size_t> VectorIndex::candidates(const DenseVector& query, std::size_t probes,
                                                 std::size_t memory, std::size_t max_rows) {
    auto needle = routing_vector(query, metric());
    if (!needle)
        throw Error(ErrorCode::invalid_value, "cosine index queries require a nonzero vector");
    if (needle->size() != dimensions() || probes == 0 || probes > lists())
        throw Error(ErrorCode::invalid_value,
                    "IVF dimensions or probe count do not match the index");
    std::vector<std::pair<long double, std::size_t>> ranked;
    ranked.reserve(lists());
    for (std::size_t index = 0; index < lists(); ++index)
        ranked.emplace_back(score(*needle, impl_->centers[index], metric()), index);
    std::ranges::sort(ranked);
    std::size_t count = 0;
    for (const auto& entry : std::span(ranked).first(probes))
        count += impl_->entries[entry.second].count;
    if (count > max_rows)
        throw Error(ErrorCode::resource_limit, "query exceeded the row scan limit");
    if (count > memory / sizeof(std::size_t))
        too_large();
    std::vector<std::size_t> result;
    result.reserve(count);
    for (const auto& entry : std::span(ranked).first(probes))
        impl_->read_list(entry.second, [&](std::size_t row) { result.push_back(row); });
    std::ranges::sort(result);
    if (std::ranges::adjacent_find(result) != result.end())
        malformed("duplicate row identifiers");
    return result;
}

void VectorIndex::verify() {
    for (std::size_t list = 0; list < lists(); ++list)
        impl_->read_list(list, [](std::size_t) {});
}

} // namespace stratum::detail
