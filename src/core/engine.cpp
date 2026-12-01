#include "stratum/engine.hpp"

#include "io/csv.hpp"
#include "version.hpp"

namespace stratum {

std::string_view version() noexcept { return detail::build_version; }

Table Engine::load_csv(const std::filesystem::path& path) const {
    return detail::read_csv_file(path, nullptr);
}

Table Engine::load_csv(const std::filesystem::path& path, const Schema& schema) const {
    return detail::read_csv_file(path, &schema);
}

} // namespace stratum
