#pragma once

#include "db/catalog.hpp"
#include "sql/expression.hpp"
#include "stratum/database.hpp"

namespace stratum::detail {

[[nodiscard]] QueryResult execute_select(Select query, const Catalog& catalog,
                                         const QueryOptions& options);
void add_fields(std::vector<Field>& fields, const Table& table, std::string_view qualifier,
                std::size_t source);

} // namespace stratum::detail
