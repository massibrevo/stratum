#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "storage/snapshot.hpp"

namespace stratum::detail {

[[nodiscard]] bool valid_table_name(std::string_view name) noexcept;

class WriteLock {
  public:
    explicit WriteLock(const std::filesystem::path& directory);
    ~WriteLock();
    WriteLock(const WriteLock&) = delete;
    WriteLock& operator=(const WriteLock&) = delete;

  private:
    std::filesystem::path path_;
};

class Catalog {
  public:
    Catalog() = default;
    explicit Catalog(const std::filesystem::path& directory);

    [[nodiscard]] WriteLock lock_writer() const { return WriteLock(directory_); }
    [[nodiscard]] std::shared_ptr<const Table> load(std::string_view name) const;
    [[nodiscard]] TableSummary summarize(std::string_view name) const;
    [[nodiscard]] bool contains(std::string_view name) const;
    [[nodiscard]] std::vector<std::string> names() const;

    // Persistent callers hold a WriteLock across the read, change, and commit.
    void put(std::string_view name, Table table);
    void drop(std::string_view name);

  private:
    [[nodiscard]] std::filesystem::path table_path(std::string_view name) const;

    std::filesystem::path directory_;
    std::map<std::string, std::shared_ptr<const Table>, std::less<>> tables_;
};

} // namespace stratum::detail
