#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <benchmark/benchmark.h>

#include "stratum/database.hpp"
#include "stratum/engine.hpp"

namespace {

stratum::Schema transaction_schema() {
    using stratum::DataType;
    return stratum::Schema({{"transaction_id", DataType::int64},
                            {"country", DataType::string},
                            {"amount", DataType::double_precision},
                            {"year", DataType::int64}});
}

void ingest_csv(benchmark::State& state, const std::filesystem::path& path) {
    const auto bytes = static_cast<std::int64_t>(std::filesystem::file_size(path));
    const auto schema = transaction_schema();
    const stratum::Engine engine;
    std::int64_t rows = 0;
    for (auto _ : state) {
        const auto table = engine.load_csv(path, schema);
        rows = static_cast<std::int64_t>(table.row_count());
        benchmark::DoNotOptimize(rows);
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * rows);
    state.SetBytesProcessed(state.iterations() * bytes);
}

void scan_amount(benchmark::State& state, const std::filesystem::path& path) {
    const auto table = stratum::Engine{}.load_csv(path, transaction_schema());
    const auto amounts = table.column("amount").values<double>();
    const double* data = amounts.data();
    for (auto _ : state) {
        benchmark::DoNotOptimize(data);
        double total = 0.0;
        for (std::size_t row = 0; row < amounts.size(); ++row) {
            total += data[row];
        }
        benchmark::DoNotOptimize(total);
    }
    const auto values = state.iterations() * static_cast<std::int64_t>(amounts.size());
    state.SetItemsProcessed(values);
    state.SetBytesProcessed(values * static_cast<std::int64_t>(sizeof(double)));
}

void sql_query(benchmark::State& state, const std::filesystem::path& path,
               std::string_view statement) {
    stratum::Database database;
    stratum::ImportOptions options;
    options.schema = transaction_schema();
    (void)database.import_csv("transactions", path, options);
    std::int64_t scanned = 0;
    for (auto _ : state) {
        const auto result = database.execute(statement);
        auto rows = result.rows.size();
        benchmark::DoNotOptimize(rows);
        scanned = static_cast<std::int64_t>(result.metrics.rows_scanned);
    }
    if (scanned != 0)
        state.SetItemsProcessed(state.iterations() * scanned);
}

} // namespace

int main(int argc, char* argv[]) {
    constexpr std::string_view csv_option = "--csv=";
    std::vector<std::filesystem::path> inputs;
    int remaining = 1;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument.starts_with(csv_option)) {
            inputs.emplace_back(argument.substr(csv_option.size()));
        } else {
            argv[remaining++] = argv[index];
        }
    }
    argv[remaining] = nullptr;
    benchmark::Initialize(&remaining, argv);
    if (benchmark::ReportUnrecognizedArguments(remaining, argv) || inputs.empty()) {
        std::cerr << "Usage: stratum_bench --csv=FILE [--csv=FILE ...] [--benchmark_* options]\n";
        return 2;
    }
    try {
        for (std::size_t index = 0; index < inputs.size(); ++index) {
            const auto& path = inputs[index];
            const auto label = std::to_string(index + 1) + "/" + path.filename().string();
            benchmark::RegisterBenchmark("csv_ingest/" + label, ingest_csv, path)->UseRealTime();
            benchmark::RegisterBenchmark("amount_scan/" + label, scan_amount, path)->UseRealTime();
            benchmark::RegisterBenchmark(
                "sql_filtered_sum/" + label, sql_query, path,
                "SELECT SUM(amount) FROM transactions WHERE amount >= 1000.00")
                ->UseRealTime();
            benchmark::RegisterBenchmark(
                "sql_group_by/" + label, sql_query, path,
                "SELECT country, COUNT(*), SUM(amount) AS total FROM transactions "
                "GROUP BY country ORDER BY total DESC")
                ->UseRealTime();
            benchmark::RegisterBenchmark("sql_order_limit/" + label, sql_query, path,
                                         "SELECT transaction_id, amount FROM transactions "
                                         "ORDER BY amount DESC LIMIT 10")
                ->UseRealTime();
            benchmark::RegisterBenchmark("sql_metadata_count/" + label, sql_query, path,
                                         "SELECT COUNT(*) FROM transactions")
                ->UseRealTime();
        }
        const auto matched = benchmark::RunSpecifiedBenchmarks();
        benchmark::Shutdown();
        return matched == 0 ? 2 : 0;
    } catch (const std::exception& error) {
        std::cerr << "stratum_bench: " << error.what() << '\n';
        return 1;
    }
}
