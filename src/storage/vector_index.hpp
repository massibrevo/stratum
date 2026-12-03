#pragma once

#include <filesystem>
#include <functional>
#include <memory>

#include "storage/segments.hpp"

namespace stratum::detail {

enum class VectorMetric : std::uint8_t { cosine, l2 };

inline constexpr std::size_t max_ivf_lists = 128;
inline constexpr std::size_t default_index_memory = 256U * 1024U * 1024U;

struct IndexBuildResult {
    std::size_t rows;
    std::size_t visits;
};

[[nodiscard]] IndexBuildResult
write_vector_index(const std::filesystem::path& path, std::string_view table, std::size_t column,
                   const Manifest& manifest, VectorMetric metric, std::size_t lists,
                   std::size_t memory, const std::function<Value(std::size_t)>& read_row);

class VectorIndex {
  public:
    explicit VectorIndex(const std::filesystem::path& path,
                         std::size_t metadata_budget = default_index_memory);
    ~VectorIndex();
    VectorIndex(const VectorIndex&) = delete;
    VectorIndex& operator=(const VectorIndex&) = delete;

    [[nodiscard]] std::string_view table() const;
    [[nodiscard]] std::string_view column() const;
    [[nodiscard]] VectorMetric metric() const;
    [[nodiscard]] std::size_t dimensions() const;
    [[nodiscard]] std::size_t lists() const;
    [[nodiscard]] std::size_t rows() const;
    [[nodiscard]] std::size_t memory() const;
    [[nodiscard]] std::uint64_t bytes_read() const;
    // The snapshots must share an identical sequence of blocks up to the shorter one.
    [[nodiscard]] std::optional<std::size_t> covered_rows(const Manifest& manifest) const;

    [[nodiscard]] std::vector<std::size_t> candidates(const DenseVector& query, std::size_t probes,
                                                      std::size_t memory, std::size_t max_rows);
    [[nodiscard]] IndexBuildResult refresh(const std::filesystem::path& path,
                                           const Manifest& manifest, std::size_t memory,
                                           std::size_t max_rows,
                                           const std::function<Value(std::size_t)>& read_row);
    void verify();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace stratum::detail
