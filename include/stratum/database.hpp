#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "stratum/storage/schema.hpp"

namespace stratum {

/** Metadata for a column returned by a statement. */
struct ResultColumn {
    std::string name;             ///< Output name in projection order.
    std::optional<DataType> type; ///< Static type when known, including for empty results.
};

/** Work measured by a statement on the calling thread. */
struct QueryMetrics {
    std::size_t rows_scanned = 0;         ///< Rows visited in scans and join index construction.
    std::chrono::nanoseconds elapsed{};   ///< Elapsed time including catalog access.
    std::uint64_t storage_bytes_read = 0; ///< Logical snapshot bytes read by query operators.
};

/** An owned statement result. Mutations report the affected row count. */
struct QueryResult {
    std::vector<ResultColumn> columns;        ///< Result column metadata.
    std::vector<std::vector<Value>> rows;     ///< Result data in display order.
    std::optional<std::size_t> affected_rows; ///< Present for successful changes.
    QueryMetrics metrics;                     ///< Execution measurements.
    bool truncated = false; ///< Indicates a client-imposed cap omitted result rows.
};

/** Client-side execution and result limits. */
struct QueryOptions {
    std::optional<std::size_t> max_rows =
        std::nullopt; ///< Caps returned rows independently of SQL LIMIT.
    std::optional<std::size_t> max_scan_rows =
        std::nullopt; ///< Maximum row visits across the statement.
};

/** CSV import settings. Without a schema, types are inferred from the complete file. */
struct ImportOptions {
    std::optional<Schema> schema; ///< Explicit ordered header and type definitions.
    bool replace = false;         ///< Replace an existing table after successful ingestion.
    bool all_text = false;        ///< Preserve all decoded field bytes as text.
};

/** Executes SQL against an in-memory catalog or a persistent local directory. */
class Database {
  public:
    /** Creates an empty in-memory database. */
    Database();
    /** Opens or initializes a database directory. */
    explicit Database(const std::filesystem::path& directory);
    /** Releases the database handle. Each successful mutation is already committed. */
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    /** Parses, binds, and executes a single SQL statement. */
    [[nodiscard]] QueryResult execute(std::string_view sql, const QueryOptions& options = {});
    /** Loads a CSV into a new table or explicitly replaces an existing table. */
    [[nodiscard]] std::size_t import_csv(std::string_view table, const std::filesystem::path& path,
                                         const ImportOptions& options = {});

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace stratum
