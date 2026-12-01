#pragma once

#include <stdexcept>
#include <string>

namespace stratum {

/** Classifies failures independently of diagnostic text. */
enum class ErrorCode {
    invalid_schema,  ///< An invalid column definition or list of definitions.
    invalid_table,   ///< Column buffers do not satisfy the table invariants.
    type_mismatch,   ///< Typed access requested a different column type.
    out_of_range,    ///< A row index, column index, or column name was unavailable.
    file_open,       ///< The input file could not be opened.
    file_read,       ///< Reading from the open input failed.
    invalid_csv,     ///< A header or record violated the CSV format.
    schema_mismatch, ///< An explicit schema did not match the CSV header.
    invalid_value,   ///< A data field could not be converted to its declared type.
};

/** Expected errors reported by the library. what() contains human-readable context. */
class Error : public std::runtime_error {
  public:
    /** Associates a classified error with a diagnostic. */
    Error(ErrorCode code, const std::string& message) : std::runtime_error(message), code_(code) {}

    /** Returns the classification supplied at construction. */
    [[nodiscard]] ErrorCode code() const noexcept { return code_; }

  private:
    ErrorCode code_;
};

} // namespace stratum
