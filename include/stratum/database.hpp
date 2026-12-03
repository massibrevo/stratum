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
    std::size_t rows_scanned = 0;          ///< Rows visited in scans and join index construction.
    std::chrono::nanoseconds elapsed{};    ///< Elapsed time including catalog access.
    std::uint64_t storage_bytes_read = 0;  ///< Logical snapshot bytes read by query operators.
    std::size_t blocks_skipped = 0;        ///< Blocks excluded using persisted statistics.
    std::uint64_t spill_bytes_written = 0; ///< Bytes written to query scratch files.
    std::size_t scan_workers = 1;          ///< Maximum workers used in a parallel scan.
    std::size_t vector_candidates = 0;     ///< Candidate row IDs selected by vector indexes.
    std::size_t vector_lists_probed = 0;   ///< IVF lists requested by approximate scans.
    std::uint64_t vector_index_bytes = 0;  ///< Logical index metadata and posting bytes read.
    std::size_t vector_tail_rows_scanned = 0; ///< Appended rows visited alongside partial IVF probes.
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
    std::optional<std::size_t> max_memory_bytes = std::nullopt; ///< Managed query working memory.
    std::size_t max_temp_bytes = 1024U * 1024U * 1024U; ///< Maximum live query scratch bytes.
    std::filesystem::path temp_directory = {};          ///< Filesystem for temporary query data.
    std::size_t threads = 1;                            ///< Upper bound on scan workers.
};

/** CSV import settings. Without a schema, types are inferred from the complete file. */
struct ImportOptions {
    std::optional<Schema> schema; ///< Explicit ordered header and type definitions.
    bool replace = false;         ///< Replace an existing table after successful ingestion.
    bool all_text = false;        ///< Preserve all decoded field bytes as text.
    bool append = false;          ///< Append using the schema of an existing table.
};

/** Executes SQL against an in-memory catalog or a persistent local directory. */
class Database {
  public:
    /** Creates an empty in-memory database. */
    Database();
    /** Opens or initializes a database directory. */
    explicit Database(const std::filesystem::path& directory);
    /** Releases the database handle and rolls back an open transaction. */
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    /** Parses, binds, and executes a single SQL statement. */
    [[nodiscard]] QueryResult execute(std::string_view sql, const QueryOptions& options = {});
    /** Executes a semicolon-delimited script and returns its last statement result. */
    [[nodiscard]] QueryResult execute_script(std::string_view sql, const QueryOptions& options = {});
    /** Imports CSV into a new or existing table with one successful commit. */
    [[nodiscard]] std::size_t import_csv(std::string_view table, const std::filesystem::path& path,
                                         const ImportOptions& options = {});

    /** Converts a legacy persistent table to blocks. Returns false if already migrated. */
    bool migrate(std::string_view table);
    /** Verifies structure and checksums for all committed tables. */
    void verify();
    /** Creates a verified, independently readable backup in a new directory. */
    void backup(const std::filesystem::path& destination);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace stratum
