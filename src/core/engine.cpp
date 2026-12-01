#include "stratum/engine.hpp"

#include <fstream>
#include <string>

#include "io/csv.hpp"
#include "stratum/error.hpp"
#include "version.hpp"

namespace stratum {
namespace {

Table load_file(const std::filesystem::path& path, const Schema* schema) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw Error(ErrorCode::file_open, "cannot open CSV file '" + path.string() + "'");
    }
    try {
        return detail::read_csv(input, schema);
    } catch (const Error& error) {
        throw Error(error.code(), path.string() + ": " + error.what());
    }
}

} // namespace

std::string_view version() noexcept { return detail::build_version; }

Table Engine::load_csv(const std::filesystem::path& path) const { return load_file(path, nullptr); }

Table Engine::load_csv(const std::filesystem::path& path, const Schema& schema) const {
    return load_file(path, &schema);
}

} // namespace stratum
