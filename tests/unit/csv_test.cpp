#include <cmath>
#include <cstdint>
#include <ios>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "io/csv.hpp"
#include "test_support.hpp"

namespace stratum {
namespace {

using test::expect_error;

TEST(CsvRecords, DecodesQuotesAndPreservesQuotedLineEndings) {
    std::istringstream input("text,flag\r\n\"hello,\"\"world\"\"\r\nagain\",true\nplain,false");
    detail::CsvRecords records(input);
    std::vector<std::string> fields;
    ASSERT_TRUE(records.next(fields));
    EXPECT_EQ(fields, (std::vector<std::string>{"text", "flag"}));
    ASSERT_TRUE(records.next(fields));
    EXPECT_EQ(fields, (std::vector<std::string>{"hello,\"world\"\r\nagain", "true"}));
    ASSERT_TRUE(records.next(fields));
    EXPECT_EQ(fields, (std::vector<std::string>{"plain", "false"}));
    EXPECT_EQ(records.record_number(), 3U);
    EXPECT_FALSE(records.next(fields));
}

TEST(CsvRecords, PreservesEmptyFieldsAndDoesNotInventFinalRecord) {
    std::istringstream input(",x,\n\"\",,");
    detail::CsvRecords records(input);
    std::vector<std::string> fields;
    ASSERT_TRUE(records.next(fields));
    EXPECT_EQ(fields, (std::vector<std::string>{"", "x", ""}));
    ASSERT_TRUE(records.next(fields));
    EXPECT_EQ(fields, (std::vector<std::string>{"", "", ""}));
    EXPECT_FALSE(records.next(fields));
}

TEST(CsvRecords, RejectsInvalidQuoteTransitionsAndBareCR) {
    for (const auto* record :
         {"\"unterminated", "pa\"rt", "\"closed\"tail", "field\rx", "field\r"}) {
        SCOPED_TRACE(record);
        std::istringstream input(record);
        detail::CsvRecords records(input);
        std::vector<std::string> fields;
        expect_error([&] { (void)records.next(fields); }, ErrorCode::invalid_csv,
                     "record 1, field 1");
    }
}

TEST(CsvRecords, DistinguishesReadFailureFromEndOfFile) {
    struct FailingBuffer : std::streambuf {
        int_type underflow() override { throw std::runtime_error("simulated I/O failure"); }
    } buffer;
    std::istream input(&buffer);
    detail::CsvRecords records(input);
    std::vector<std::string> fields;
    expect_error([&] { (void)records.next(fields); }, ErrorCode::file_read, "record 1");
}

TEST(CsvConversion, ReadsNumericExtremesAndBooleanSpellings) {
    const Schema schema({{"id", DataType::int64},
                         {"amount", DataType::double_precision},
                         {"flag", DataType::boolean}});
    std::istringstream input("id,amount,flag\n"
                             "-9223372036854775808,1.7976931348623157e308,true\n"
                             "9223372036854775807,4.9406564584124654e-324,false\n"
                             "\"+17\",-0.0,1\n19,+.5e1,0");
    const auto table = detail::read_csv(input, &schema);
    const auto ids = table.column(0).values<std::int64_t>();
    const auto amounts = table.column(1).values<double>();
    const auto flags = table.column(2).values<Boolean>();
    ASSERT_EQ(ids.size(), 4U);
    EXPECT_EQ(ids[0], std::numeric_limits<std::int64_t>::min());
    EXPECT_EQ(ids[1], std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(ids[2], 17);
    EXPECT_EQ(amounts[0], std::numeric_limits<double>::max());
    EXPECT_EQ(amounts[1], std::numeric_limits<double>::denorm_min());
    EXPECT_TRUE(std::signbit(amounts[2]));
    EXPECT_DOUBLE_EQ(amounts[3], 5.0);
    EXPECT_EQ(flags[0], Boolean::true_value);
    EXPECT_EQ(flags[1], Boolean::false_value);
    EXPECT_EQ(flags[2], Boolean::true_value);
    EXPECT_EQ(flags[3], Boolean::false_value);
}

TEST(CsvConversion, RejectsInvalidAndOutOfRangeNumbers) {
    const Schema integers({{"value", DataType::int64}});
    const Schema doubles({{"value", DataType::double_precision}});

    for (const auto* text :
         {"9223372036854775808", "-9223372036854775809", "2x", " 2", "2 ", "+-2", "0x12", "\"\""}) {
        SCOPED_TRACE(text);
        std::istringstream input(std::string("value\n") + text);
        expect_error([&] { (void)detail::read_csv(input, &integers); }, ErrorCode::invalid_value,
                     "record 2, field 1: column 'value'");
    }
    for (const auto* text : {"1e309", "-1e-9999", "nan", "-inf", "0x1p0", "\"1,5\"", "1.5x", " 1",
                             "1 ", "1e", "\"\""}) {
        SCOPED_TRACE(text);
        std::istringstream input(std::string("value\n") + text);
        expect_error([&] { (void)detail::read_csv(input, &doubles); }, ErrorCode::invalid_value,
                     "record 2, field 1");
    }
}

TEST(CsvConversion, RejectsUnknownAndEmptyBooleans) {
    const Schema schema({{"flag", DataType::boolean}});
    for (const auto* text : {"yes", "True", "2", "\"\""}) {
        SCOPED_TRACE(text);
        std::istringstream input(std::string("flag\n") + text);
        expect_error([&] { (void)detail::read_csv(input, &schema); }, ErrorCode::invalid_value,
                     "expected true, false, 1, or 0");
    }
}

TEST(CsvReader, RejectsEmptyInputAndInvalidHeaders) {
    for (const auto* text : {"", "\n", "a,\n", "same,same\n",
                             "\xef\xbb\xbf"
                             "id\n"}) {
        SCOPED_TRACE(text);
        std::istringstream input(text);
        expect_error([&] { (void)detail::read_csv(input); }, ErrorCode::invalid_csv, "record 1");
    }
}

TEST(CsvReader, RejectsExtraOrMissingFieldsAndMismatchedHeaders) {
    for (const auto* text : {"a,b\n1\n", "a,b\n1,2,3\n"}) {
        std::istringstream input(text);
        expect_error([&] { (void)detail::read_csv(input); }, ErrorCode::invalid_csv,
                     "record 2: expected 2 fields");
    }

    const Schema schema({{"id", DataType::int64}, {"name", DataType::string}});
    std::istringstream missing("id\n");
    expect_error([&] { (void)detail::read_csv(missing, &schema); }, ErrorCode::schema_mismatch,
                 "expected 2 columns");
    std::istringstream reordered("name,id\n");
    expect_error([&] { (void)detail::read_csv(reordered, &schema); }, ErrorCode::schema_mismatch,
                 "expected column 'id'");
}

} // namespace
} // namespace stratum
