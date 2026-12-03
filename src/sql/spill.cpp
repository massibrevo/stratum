#include "sql/spill.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <limits>
#include <type_traits>
#include <utility>

#include "storage/segments.hpp"

namespace stratum::detail {
namespace {

[[noreturn]] void io_failure() {
    throw Error(ErrorCode::database_io, "could not read or write query scratch data");
}

[[noreturn]] void memory_failure() {
    throw Error(ErrorCode::resource_limit, "query exceeded the managed memory budget");
}

template <typename T> void write(std::ostream& out, const T& value) {
    out.write(reinterpret_cast<const char*>(&value), static_cast<std::streamsize>(sizeof(value)));
}

template <typename T> T read(std::istream& in) {
    T value{};
    if (!in.read(reinterpret_cast<char*>(&value), static_cast<std::streamsize>(sizeof(value))))
        io_failure();
    return value;
}

std::size_t encoded_size(const std::vector<Value>& values) {
    auto size = sizeof(std::size_t);
    for (const auto& value : values) {
        size += 1;
        size += std::visit(
            [](const auto& item) -> std::size_t {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::same_as<T, std::monostate>)
                    return 0;
                else if constexpr (std::same_as<T, std::string>)
                    return sizeof(std::size_t) + item.size();
                else if constexpr (std::same_as<T, DenseVector>)
                    return sizeof(std::size_t) + item.elements().size_bytes();
                else
                    return sizeof(T);
            },
            value);
    }
    return size;
}

void encode(std::ostream& output, const std::vector<Value>& values) {
    write(output, values.size());
    for (const auto& value : values) {
        write(output, static_cast<std::uint8_t>(value.index()));
        std::visit(
            [&](const auto& item) {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::same_as<T, std::string>) {
                    write(output, item.size());
                    output.write(item.data(), static_cast<std::streamsize>(item.size()));
                } else if constexpr (std::same_as<T, DenseVector>) {
                    const auto elements = item.elements();
                    write(output, elements.size());
                    output.write(reinterpret_cast<const char*>(elements.data()),
                                 static_cast<std::streamsize>(elements.size_bytes()));
                } else if constexpr (!std::same_as<T, std::monostate>) {
                    write(output, item);
                }
            },
            value);
    }
}

std::vector<Value> decode(std::istream& input, std::size_t& remaining) {
    const auto count = read<std::size_t>(input);
    if (count > remaining / sizeof(Value))
        memory_failure();
    remaining -= count * sizeof(Value);
    std::vector<Value> values;
    values.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        switch (read<std::uint8_t>(input)) {
        case 0:
            values.emplace_back();
            break;
        case 1:
            values.emplace_back(read<std::int64_t>(input));
            break;
        case 2:
            values.emplace_back(read<double>(input));
            break;
        case 3:
            values.emplace_back(read<Boolean>(input));
            break;
        case 4: {
            const auto length = read<std::size_t>(input);
            if (length > remaining)
                memory_failure();
            remaining -= length;
            std::string text(length, '\0');
            if (!input.read(text.data(), static_cast<std::streamsize>(length)))
                io_failure();
            values.emplace_back(std::move(text));
            break;
        }
        case 5: {
            const auto width = read<std::size_t>(input);
            if (width == 0 || width > max_vector_dimensions)
                io_failure();
            if (width > remaining / sizeof(double))
                memory_failure();
            remaining -= width * sizeof(double);
            std::vector<double> elements(width);
            if (!input.read(reinterpret_cast<char*>(elements.data()),
                            static_cast<std::streamsize>(width * sizeof(double))))
                io_failure();
            values.emplace_back(DenseVector(std::move(elements)));
            break;
        }
        default:
            io_failure();
        }
    }
    return values;
}

void append_record(QueryResources& resources, const std::filesystem::path& path,
                   std::ostream& output, const Candidate& record) {
    const auto size =
        sizeof(record.ordinal) + encoded_size(record.values) + encoded_size(record.sort_keys);
    resources.allocate(path, size);
    write(output, record.ordinal);
    encode(output, record.values);
    encode(output, record.sort_keys);
    if (!output)
        io_failure();
    resources.wrote(size);
}

std::optional<Candidate> next_record(std::istream& input, std::size_t maximum) {
    if (input.peek() == std::char_traits<char>::eof()) {
        if (input.bad() || !input.eof())
            io_failure();
        return std::nullopt;
    }
    const auto ordinal = read<std::size_t>(input);
    auto values = decode(input, maximum);
    auto keys = decode(input, maximum);
    return Candidate{std::move(values), std::move(keys), ordinal};
}

} // namespace

QueryResources::QueryResources(const QueryOptions& options, QueryMetrics& metrics)
    : memory_(options.max_memory_bytes ? std::optional(*options.max_memory_bytes / 2)
                                       : std::nullopt),
      temp_limit_(options.max_temp_bytes), base_(options.temp_directory), metrics_(metrics) {}

QueryResources::~QueryResources() {
    if (!directory_.empty()) {
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
    }
}

std::size_t QueryResources::available() const {
    return memory_.value_or(std::numeric_limits<std::size_t>::max()) - used_;
}

void QueryResources::retain(std::size_t bytes) {
    if (!memory_)
        return;
    if (bytes > available())
        memory_failure();
    used_ += bytes;
}

void QueryResources::release(std::size_t bytes) {
    if (memory_)
        used_ -= bytes;
}

std::filesystem::path QueryResources::file() {
    if (temp_limit_ == 0)
        throw Error(ErrorCode::resource_limit,
                    "query scratch is disabled by the temporary storage budget");
    if (directory_.empty()) {
        static std::atomic_uint64_t serial = 0;
        const auto base = base_.empty() ? std::filesystem::temp_directory_path() : base_;
        std::filesystem::create_directories(base);
        const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 16; ++attempt) {
            const auto id = serial.fetch_add(1, std::memory_order_relaxed);
            auto candidate =
                base / ("stratum-query-" + std::to_string(stamp) + "-" + std::to_string(id));
            if (std::filesystem::create_directory(candidate)) {
                directory_ = std::move(candidate);
#ifndef _WIN32
                std::filesystem::permissions(directory_, std::filesystem::perms::owner_all);
#endif
                break;
            }
        }
        if (directory_.empty())
            throw Error(ErrorCode::database_io, "could not reserve a query scratch directory");
    }
    auto path = directory_ / std::to_string(next_file_++);
    files_.emplace(path, 0);
    return path;
}

void QueryResources::allocate(const std::filesystem::path& path, std::size_t bytes) {
    if (bytes > temp_limit_ - temp_used_)
        throw Error(ErrorCode::resource_limit, "query exceeded the temporary storage budget");
    temp_used_ += bytes;
    files_.at(path) += bytes;
}

void QueryResources::wrote(std::size_t bytes) {
    auto& total = metrics_.spill_bytes_written;
    total += std::min<std::uint64_t>(bytes, std::numeric_limits<std::uint64_t>::max() - total);
}

void QueryResources::remove(const std::filesystem::path& path) {
    std::filesystem::remove(path);
    temp_used_ -= files_.at(path);
    files_.erase(path);
}

void MemoryCharge::add(std::size_t bytes) {
    if (resources_.bounded()) {
        resources_.retain(bytes);
        bytes_ += bytes;
    }
}

void MemoryCharge::subtract(std::size_t bytes) {
    resources_.release(bytes);
    bytes_ -= bytes;
}

void MemoryCharge::clear() {
    resources_.release(bytes_);
    bytes_ = 0;
}

std::size_t candidate_memory(const Candidate& record) {
    return sizeof(Candidate) * 2 + row_memory(record.values) + row_memory(record.sort_keys);
}

ExternalSort::ExternalSort(QueryResources& resources, Compare compare)
    : resources_(resources), compare_(std::move(compare)) {}

void ExternalSort::flush(std::vector<Candidate>& records) {
    if (records.empty())
        return;
    std::sort(records.begin(), records.end(), compare_);
    auto path = resources_.file();
    std::ofstream output(path, std::ios::binary);
    for (const auto& candidate : records)
        append_record(resources_, path, output, candidate);
    output.close();
    if (!output)
        io_failure();
    std::vector<Candidate>().swap(records);
    // Merge equally sized levels as they are produced to bound open files and merge depth.
    auto level = runs_.begin();
    while (level != runs_.end() && !level->empty()) {
        path = merge(*level, path);
        level->clear();
        ++level;
    }
    if (level == runs_.end())
        runs_.push_back(std::move(path));
    else
        *level = std::move(path);
}

std::filesystem::path ExternalSort::merge(const std::filesystem::path& a,
                                          const std::filesystem::path& b) {
    const auto path = resources_.file();
    const auto cap = resources_.available() / 4;
    std::ifstream first(a, std::ios::binary);
    std::ifstream second(b, std::ios::binary);
    std::ofstream output(path, std::ios::binary);
    auto left = next_record(first, cap);
    auto right = next_record(second, cap);
    while (left || right) {
        if (left && (!right || compare_(*left, *right))) {
            append_record(resources_, path, output, *left);
            left.reset();
            left = next_record(first, cap);
        } else {
            append_record(resources_, path, output, *right);
            right.reset();
            right = next_record(second, cap);
        }
    }
    output.close();
    if (!output)
        io_failure();
    first.close();
    second.close();
    resources_.remove(a);
    resources_.remove(b);
    return path;
}

void ExternalSort::drain(const std::function<bool(Candidate&&)>& consume) {
    std::filesystem::path result;
    for (const auto& path : runs_) {
        if (!path.empty())
            result = result.empty() ? path : merge(result, path);
    }
    if (result.empty())
        return;
    std::ifstream input(result, std::ios::binary);
    while (auto record = next_record(input, resources_.available() / 2)) {
        if (!consume(std::move(*record)))
            break;
    }
    input.close();
    resources_.remove(result);
    runs_.clear();
}

DiskJoin::DiskJoin(QueryResources& resources, std::size_t rows)
    : resources_(resources), path_(resources.file()),
      file_(path_, std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc),
      buckets_(std::bit_ceil(std::max<std::size_t>(1, rows / 4))),
      end_(static_cast<std::uint64_t>(buckets_) * sizeof(std::uint64_t)) {
    if (end_ > std::numeric_limits<std::streamoff>::max())
        throw Error(ErrorCode::resource_limit, "hash index is too large for query scratch");
    resources_.allocate(path_, static_cast<std::size_t>(end_));
    // Extend the file with a sparse, zero-initialized bucket array.
    const std::uint64_t zero = 0;
    write(end_ - sizeof(zero), std::as_bytes(std::span(&zero, 1)));
}

DiskJoin::~DiskJoin() {
    file_.close();
    try {
        resources_.remove(path_);
    } catch (const std::filesystem::filesystem_error&) {
        // The entire scratch directory is retried at statement teardown.
    }
}

std::uint64_t DiskJoin::bucket(std::size_t hash) const {
    return static_cast<std::uint64_t>(hash & (buckets_ - 1)) * sizeof(std::uint64_t);
}

void DiskJoin::read(std::uint64_t offset, std::span<std::byte> bytes) {
    if (!file_.seekg(static_cast<std::streamoff>(offset)) ||
        !file_.read(reinterpret_cast<char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size())))
        io_failure();
}

void DiskJoin::write(std::uint64_t offset, std::span<const std::byte> bytes) {
    if (!file_.seekp(static_cast<std::streamoff>(offset)) ||
        !file_.write(reinterpret_cast<const char*>(bytes.data()),
                     static_cast<std::streamsize>(bytes.size())))
        io_failure();
    resources_.wrote(bytes.size());
}

void DiskJoin::insert(std::size_t hash, std::size_t row) {
    std::uint64_t head = 0;
    const auto offset = bucket(hash);
    read(offset, std::as_writable_bytes(std::span(&head, 1)));
    const Entry entry{hash, row, head};
    if (end_ >
        static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()) - sizeof(entry))
        throw Error(ErrorCode::resource_limit, "hash index is too large for query scratch");
    resources_.allocate(path_, sizeof(entry));
    write(end_, std::as_bytes(std::span(&entry, 1)));
    write(offset, std::as_bytes(std::span(&end_, 1)));
    end_ += sizeof(entry);
}

bool DiskJoin::probe(std::size_t hash, const std::function<bool(std::size_t)>& consume) {
    std::uint64_t head = 0;
    read(bucket(hash), std::as_writable_bytes(std::span(&head, 1)));
    while (head != 0) {
        Entry entry{};
        read(head, std::as_writable_bytes(std::span(&entry, 1)));
        if (entry.hash == hash && !consume(static_cast<std::size_t>(entry.row)))
            return false;
        head = entry.next;
    }
    return true;
}

} // namespace stratum::detail
