#pragma once

#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <span>

#include "stratum/database.hpp"

namespace stratum::detail {

class QueryResources {
  public:
    QueryResources(const QueryOptions& options, QueryMetrics& metrics);
    ~QueryResources();
    QueryResources(const QueryResources&) = delete;
    QueryResources& operator=(const QueryResources&) = delete;

    [[nodiscard]] bool bounded() const { return memory_.has_value(); }
    [[nodiscard]] std::size_t available() const;
    void retain(std::size_t bytes);
    void release(std::size_t bytes);

    [[nodiscard]] std::filesystem::path file();
    void allocate(const std::filesystem::path& path, std::size_t bytes);
    void wrote(std::size_t bytes);
    void remove(const std::filesystem::path& path);

  private:
    std::optional<std::size_t> memory_;
    std::size_t used_ = 0;
    std::size_t temp_limit_;
    std::size_t temp_used_ = 0;
    std::filesystem::path base_;
    std::filesystem::path directory_;
    std::map<std::filesystem::path, std::size_t> files_;
    std::size_t next_file_ = 0;
    QueryMetrics& metrics_;
};

class MemoryCharge {
  public:
    explicit MemoryCharge(QueryResources& resources) : resources_(resources) {}
    ~MemoryCharge() { clear(); }
    MemoryCharge(const MemoryCharge&) = delete;
    MemoryCharge& operator=(const MemoryCharge&) = delete;
    void add(std::size_t bytes);
    void subtract(std::size_t bytes);
    void clear();
    [[nodiscard]] std::size_t bytes() const { return bytes_; }

  private:
    QueryResources& resources_;
    std::size_t bytes_ = 0;
};

struct Candidate {
    std::vector<Value> values;
    std::vector<Value> sort_keys;
    std::size_t ordinal = 0;
};

[[nodiscard]] std::size_t candidate_memory(const Candidate& record);

class ExternalSort {
  public:
    using Compare = std::function<bool(const Candidate&, const Candidate&)>;
    ExternalSort(QueryResources& resources, Compare compare);
    void flush(std::vector<Candidate>& records);
    void drain(const std::function<bool(Candidate&&)>& consume);

  private:
    std::filesystem::path merge(const std::filesystem::path& a, const std::filesystem::path& b);
    QueryResources& resources_;
    Compare compare_;
    std::vector<std::filesystem::path> runs_;
};

class DiskJoin {
  public:
    DiskJoin(QueryResources& resources, std::size_t rows);
    ~DiskJoin();
    void insert(std::size_t hash, std::size_t row);
    bool probe(std::size_t hash, const std::function<bool(std::size_t)>& consume);

  private:
    struct Entry {
        std::uint64_t hash;
        std::uint64_t row;
        std::uint64_t next;
    };

    [[nodiscard]] std::uint64_t bucket(std::size_t hash) const;
    void read(std::uint64_t offset, std::span<std::byte> bytes);
    void write(std::uint64_t offset, std::span<const std::byte> bytes);

    QueryResources& resources_;
    std::filesystem::path path_;
    std::fstream file_;
    std::size_t buckets_;
    std::uint64_t end_;
};

} // namespace stratum::detail
