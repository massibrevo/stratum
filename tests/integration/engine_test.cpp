#include <cstdint>
#include <filesystem>
#include <string>

#include <gtest/gtest.h>

#include "stratum/engine.hpp"
#include "test_support.hpp"

namespace stratum {
namespace {

const std::filesystem::path fixtures(STRATUM_FIXTURES_DIR);
const std::filesystem::path dataset(STRATUM_DATASET_DIR);

TEST(Engine, LoadsAndInspectsTransactions) {
    const Schema schema({{"transaction_id", DataType::int64},
                         {"country", DataType::string},
                         {"amount", DataType::double_precision},
                         {"year", DataType::int64}});
    const Engine engine;
    const auto table = engine.load_csv(dataset / "transactions.csv", schema);
    ASSERT_EQ(table.row_count(), 4U);
    EXPECT_EQ(table.schema().size(), 4U);
    EXPECT_EQ(table.schema().columns()[2].type, DataType::double_precision);
    EXPECT_EQ(table.column("transaction_id").at<std::int64_t>(3), 4);
    EXPECT_EQ(table.column("country").at<std::string>(2), "Germany");
    EXPECT_DOUBLE_EQ(table.column("amount").values<double>()[0], 120.5);

    const auto text_table = engine.load_csv(dataset / "transactions.csv");
    EXPECT_EQ(text_table.column("amount").at<std::string>(0), "120.50");
}

TEST(Engine, LoadsHeaderOnlyAndQuotedCRLF) {
    const Engine engine;
    const Schema schema({{"id", DataType::int64}, {"name", DataType::string}});
    const auto empty_table = engine.load_csv(fixtures / "header-only.csv", schema);
    EXPECT_EQ(empty_table.row_count(), 0U);
    EXPECT_TRUE(empty_table.column("id").values<std::int64_t>().empty());
    const auto quoted_table = engine.load_csv(fixtures / "quoted-crlf.csv", schema);
    ASSERT_EQ(quoted_table.row_count(), 3U);
    EXPECT_EQ(quoted_table.column("name").at<std::string>(0), "Cádiz, \"Spain\"");
    EXPECT_EQ(quoted_table.column("name").at<std::string>(1), "line one\r\nline two");
    EXPECT_EQ(quoted_table.column("name").at<std::string>(2), "");
}

TEST(Engine, ReportsFileAndRecordFailures) {
    const Engine engine;
    test::expect_error([&] { (void)engine.load_csv(fixtures / "no-such-file.csv"); },
                       ErrorCode::file_open, "no-such-file.csv");
    test::expect_error([&] { (void)engine.load_csv(fixtures / "extra-field.csv"); },
                       ErrorCode::invalid_csv, "extra-field.csv: record 2");
    test::expect_error([&] { (void)engine.load_csv(fixtures / "broken-quotes.csv"); },
                       ErrorCode::invalid_csv, "broken-quotes.csv: record 2, field 2");
}

} // namespace
} // namespace stratum
