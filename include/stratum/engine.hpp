#pragma once

#include <filesystem>
#include <string_view>

#include "stratum/storage/table.hpp"

/** Public interfaces for the Stratum engine. */
namespace stratum {

/** Returns the build version as a view with static lifetime. */
[[nodiscard]] std::string_view version() noexcept;

/** Stateless entry point for loading self-contained in-memory tables. */
class Engine {
  public:
    /** Use the file header for names and store each value as text. */
    [[nodiscard]] Table load_csv(const std::filesystem::path& path) const;

    /** Read typed columns using a schema with names and order matching the file header. */
    [[nodiscard]] Table load_csv(const std::filesystem::path& path, const Schema& schema) const;
};

} // namespace stratum
