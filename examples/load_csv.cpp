#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>

#include "stratum/engine.hpp"

int main(int argc, char* argv[]) {
    if (argc != 2) {
        std::cerr << "Usage: stratum_load_csv FILE\n";
        return 2;
    }
    using stratum::DataType;
    const stratum::Schema schema({{"transaction_id", DataType::int64},
                                  {"country", DataType::string},
                                  {"amount", DataType::double_precision},
                                  {"year", DataType::int64}});
    try {
        const auto table = stratum::Engine{}.load_csv(argv[1], schema);
        const auto ids = table.column("transaction_id").values<std::int64_t>();
        const auto countries = table.column("country").values<std::string>();
        const auto amounts = table.column("amount").values<double>();
        for (std::size_t row = 0; row < table.row_count(); ++row) {
            std::cout << ids[row] << '\t' << countries[row] << '\t' << amounts[row] << '\n';
        }
    } catch (const stratum::Error& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
