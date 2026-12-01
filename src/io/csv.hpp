#pragma once

#include <cstddef>
#include <filesystem>
#include <istream>
#include <string>
#include <vector>

#include "stratum/storage/table.hpp"

namespace stratum::detail {

/** Reads a record of decoded fields at a time without retaining earlier records. */
class CsvRecords {
  public:
    explicit CsvRecords(std::istream& input) : input_(input) {}

    bool next(std::vector<std::string>& fields);
    [[nodiscard]] std::size_t record_number() const noexcept { return record_number_; }

  private:
    int read_byte();
    [[noreturn]] void malformed(std::size_t field, const char* message) const;

    std::istream& input_;
    std::size_t record_number_ = 0;
};

[[nodiscard]] Table read_csv(std::istream& input, const Schema* explicit_schema = nullptr,
                             bool infer = false);
[[nodiscard]] Table read_csv_file(const std::filesystem::path& path, const Schema* schema,
                                  bool infer = false);

} // namespace stratum::detail
