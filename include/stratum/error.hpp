#pragma once

#include <stdexcept>
#include <string>

namespace stratum {

enum class ErrorCode {
    invalid_schema,
    invalid_table,
    type_mismatch,
    out_of_range,
    file_open,
    file_read,
    invalid_csv,
    schema_mismatch,
    invalid_value,
};

/** Expected errors reported by the library. what() contains human-readable context. */
class Error : public std::runtime_error {
  public:
    Error(ErrorCode code, const std::string& message) : std::runtime_error(message), code_(code) {}

    [[nodiscard]] ErrorCode code() const noexcept { return code_; }

  private:
    ErrorCode code_;
};

} // namespace stratum
