#pragma once

#include <filesystem>
#include <optional>

#include "storage/snapshot.hpp"

namespace stratum::detail {

inline constexpr std::string_view segment_directory = ".stratum-segments";
inline constexpr std::size_t segment_rows = 4096;
inline constexpr std::size_t segment_bytes = 4U * 1024U * 1024U;

struct ColumnRange {
    std::uint64_t min;
    std::uint64_t max;
};

struct Segment {
    std::string name;
    std::size_t end;
    std::vector<std::optional<ColumnRange>> ranges;
};

struct Manifest {
    Schema schema;
    std::vector<Segment> blocks;
    std::uint64_t bytes_read = 0;

    [[nodiscard]] std::size_t rows() const { return blocks.empty() ? 0 : blocks.back().end; }
};

[[nodiscard]] bool is_segmented(const std::filesystem::path& path);
[[nodiscard]] Manifest read_manifest(const std::filesystem::path& path);
void write_manifest(const std::filesystem::path& path, const Manifest& manifest);
[[nodiscard]] Value decode_bound(DataType type, std::uint64_t bits);
[[nodiscard]] bool same_schema(const Schema& a, const Schema& b);
[[nodiscard]] std::size_t row_memory(std::span<const Value> row);
[[nodiscard]] std::filesystem::path segment_path(const std::filesystem::path& directory,
                                                 const Segment& segment);
[[nodiscard]] std::unique_ptr<TableSnapshot>
open_segment(const std::filesystem::path& directory, const Manifest& manifest, std::size_t index);

class SegmentWriter {
  public:
    SegmentWriter(std::filesystem::path target, Manifest manifest);
    void add(const Table& table);
    void commit();
    [[nodiscard]] const Schema& schema() const { return manifest_.schema; }

  private:
    std::filesystem::path target_;
    Manifest manifest_;
};

class SegmentedTable {
  public:
    explicit SegmentedTable(const std::filesystem::path& path);

    [[nodiscard]] const Manifest& manifest() const { return manifest_; }
    [[nodiscard]] Value value(std::size_t column, std::size_t row);
    [[nodiscard]] std::uint64_t bytes_read() const;
    [[nodiscard]] std::unique_ptr<TableSnapshot> open(std::size_t index) const;
    void limit(std::optional<std::size_t> bytes) { memory_limit_ = bytes; }
    void verify() const;

  private:
    std::filesystem::path directory_;
    Manifest manifest_;
    std::unique_ptr<TableSnapshot> current_;
    std::size_t current_begin_ = 0;
    std::size_t current_end_ = 0;
    std::uint64_t previous_bytes_ = 0;
    std::uint64_t decoded_ = 0;
    std::vector<bool> loaded_;
    std::optional<std::size_t> memory_limit_;
};

} // namespace stratum::detail
