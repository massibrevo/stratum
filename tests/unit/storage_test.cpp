#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "stratum/storage/table.hpp"
#include "test_support.hpp"

namespace stratum {
namespace {

using test::expect_error;

TEST(Schema, PreservesOrderAndUsesExactNames) {
    const Schema schema({{"amount", DataType::double_precision}, {"Amount", DataType::int64}});
    EXPECT_EQ(schema.size(), 2U);
    EXPECT_EQ(schema.columns()[0].name, "amount");
    EXPECT_EQ(schema.find("Amount"), 1U);
    EXPECT_FALSE(schema.find("AMOUNT"));
}

TEST(Schema, RejectsInvalidDefinitions) {
    expect_error([] { (void)Schema({}); }, ErrorCode::invalid_schema, "at least one");
    expect_error([] { (void)Schema({{"", DataType::string}}); }, ErrorCode::invalid_schema,
                 "cannot be empty");
    expect_error([] { (void)Schema({{"id", DataType::int64}, {"id", DataType::string}}); },
                 ErrorCode::invalid_schema, "duplicate");
    expect_error([] { (void)Schema({{"id", static_cast<DataType>(100)}}); },
                 ErrorCode::invalid_schema, "unknown type");
}

TEST(Column, ProvidesContiguousTypedValues) {
    const Column integers(std::vector<std::int64_t>{-5, std::numeric_limits<std::int64_t>::max()});
    const Column doubles(std::vector<double>{3.5});
    const Column flags(std::vector<Boolean>{Boolean::true_value, Boolean::false_value});
    const Column strings(std::vector<std::string>{"hello", ""});

    EXPECT_EQ(integers.type(), DataType::int64);
    EXPECT_EQ(integers.size(), 2U);
    EXPECT_EQ(integers.at<std::int64_t>(1), std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(integers.values<std::int64_t>().data() + 1, &integers.at<std::int64_t>(1));
    EXPECT_EQ(doubles.type(), DataType::double_precision);
    EXPECT_DOUBLE_EQ(doubles.at<double>(0), 3.5);
    EXPECT_EQ(flags.type(), DataType::boolean);
    EXPECT_EQ(flags.at<Boolean>(1), Boolean::false_value);
    EXPECT_EQ(strings.type(), DataType::string);
    EXPECT_TRUE(strings.at<std::string>(1).empty());
}

TEST(Column, RejectsWrongTypeAndOutOfRangeAccess) {
    const Column integers(std::vector<std::int64_t>{10});
    expect_error([&] { (void)integers.values<double>(); }, ErrorCode::type_mismatch, "int64");
    expect_error([&] { (void)integers.at<std::int64_t>(1); }, ErrorCode::out_of_range, "row index");
}

TEST(Table, ChecksCountTypesAndLengths) {
    const Schema schema({{"id", DataType::int64}, {"country", DataType::string}});
    const Column ids(std::vector<std::int64_t>{1});
    const Column countries(std::vector<std::string>{"Italy"});
    const Column empty_strings(std::vector<std::string>{});

    expect_error([&] { (void)Table(schema, {ids}); }, ErrorCode::invalid_table, "column count");
    expect_error([&] { (void)Table(schema, {countries, countries}); }, ErrorCode::invalid_table,
                 "type mismatch");
    expect_error([&] { (void)Table(schema, {ids, empty_strings}); }, ErrorCode::invalid_table,
                 "row count mismatch");

    const Table table(schema, {ids, countries});
    EXPECT_EQ(table.row_count(), 1U);
    EXPECT_EQ(&table.column("country"), &table.column(1));
    expect_error([&] { (void)table.column("missing"); }, ErrorCode::out_of_range, "unknown column");
    expect_error([&] { (void)table.column(2); }, ErrorCode::out_of_range, "column index");
}

TEST(Table, OwnsCopiesAndCanBeReassigned) {
    const Table one(Schema({{"id", DataType::int64}}), {Column(std::vector<std::int64_t>{17})});
    Table copy = one;
    EXPECT_NE(copy.column(0).values<std::int64_t>().data(),
              one.column(0).values<std::int64_t>().data());
    Table moved = std::move(copy);
    EXPECT_EQ(moved.column("id").at<std::int64_t>(0), 17);
    copy = one;
    EXPECT_EQ(copy.row_count(), 1U);

    moved = Table(Schema({{"name", DataType::string}}), {Column(std::vector<std::string>{})});
    EXPECT_EQ(moved.schema().columns()[0].name, "name");
    EXPECT_EQ(moved.row_count(), 0U);
}

} // namespace
} // namespace stratum
