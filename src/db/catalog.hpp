#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "storage/files.hpp"
#include "storage/segments.hpp"
#include "storage/vector_index.hpp"

namespace stratum::detail {

[[nodiscard]] bool valid_table_name(std::string_view name) noexcept;

using ChunkConsumer = std::function<void(Table)>;
using ChunkProducer = std::function<void(const ChunkConsumer&)>;

class TableScan {
  public:
    explicit TableScan(std::shared_ptr<const Table> memory);
    TableScan(std::string_view name, const std::filesystem::path& path);

    [[nodiscard]] const Schema& schema() const;
    [[nodiscard]] std::size_t row_count() const;
    [[nodiscard]] const Column& column(std::size_t index) const;
    [[nodiscard]] Value value(std::size_t column, std::size_t row) const;
    [[nodiscard]] const SegmentedTable* segmented() const { return segmented_.get(); }
    void limit(std::optional<std::size_t> bytes);
    void verify() const;
    [[nodiscard]] std::uint64_t bytes_read() const;
    [[nodiscard]] bool projected_disk_reads() const;
    [[nodiscard]] bool on_disk() const;

  private:
    std::shared_ptr<const Table> memory_;
    std::unique_ptr<TableSnapshot> snapshot_;
    std::unique_ptr<SegmentedTable> segmented_;
    std::string name_;
    std::optional<std::size_t> memory_limit_;
    mutable std::uint64_t decoded_ = 0;
    mutable std::vector<bool> loaded_;
};

class Catalog {
  public:
    Catalog() = default;
    explicit Catalog(const std::filesystem::path& directory);

    [[nodiscard]] std::unique_ptr<FileLock> lock_writer() const;
    [[nodiscard]] bool persistent() const { return !root_.empty(); }
    void refresh() const;
    [[nodiscard]] std::filesystem::path stage_generation() const;
    void publish_generation(const std::filesystem::path& staged) const;
    [[nodiscard]] std::shared_ptr<const Table> load(std::string_view name) const;
    [[nodiscard]] std::shared_ptr<TableScan> open_scan(std::string_view name) const;
    [[nodiscard]] bool contains(std::string_view name) const;
    [[nodiscard]] std::vector<std::string> names() const;
    [[nodiscard]] std::vector<std::string> index_names() const;
    [[nodiscard]] std::unique_ptr<VectorIndex>
    open_index(std::string_view name, std::size_t memory = default_index_memory) const;

    // Persistent callers hold a FileLock across the read, change, and commit.
    void put(std::string_view name, Table table);
    void append(std::string_view name, Table table);
    void put_chunks(std::string_view name, bool append, const ChunkProducer& produce);
    bool migrate(std::string_view name);
    void backup(const std::filesystem::path& destination) const;
    void verify() const;
    void drop(std::string_view name);
    IndexBuildResult create_index(std::string_view name, std::string_view table,
                                  std::string_view column, VectorMetric metric, std::size_t lists,
                                  bool replace, std::size_t memory,
                                  std::optional<std::size_t> max_scan_rows);
    IndexBuildResult refresh_index(std::string_view name, std::size_t memory,
                                   std::optional<std::size_t> max_scan_rows);
    void drop_index(std::string_view name, bool if_exists);

  private:
    [[nodiscard]] std::filesystem::path table_path(std::string_view name) const;
    [[nodiscard]] std::filesystem::path index_path(std::string_view name) const;

    std::filesystem::path root_;
    mutable std::filesystem::path directory_;
    std::map<std::string, std::shared_ptr<const Table>, std::less<>> tables_;
};

} // namespace stratum::detail
